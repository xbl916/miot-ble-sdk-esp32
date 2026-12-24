/**
 * @file miot_port_esp32.c
 * @brief ESP32 (mbedTLS) 加密后端参考实现
 *
 * 把 SDK 的 miot_crypto_ops_t 对接到 mbedTLS。
 * 任意平台移植照此模式实现六个原语即可：
 *   hmac_sha256 / aes_ccm / ecdh_keygen / ecdh_shared / ecdsa_sign / random
 *
 * ecdsa_sign 只被 legacy PSK（驱蚊器 / 夜灯重绑）用到；不实现时标准认证
 * 完全不受影响，PSK 会退化为「不发 0x04 帧」。
 */
#include "miot_ble/miot_crypto.h"
#include "mbedtls/md.h"
/* IDF v6.0 的 mbedTLS 升到 4.x（TF-PSA）：legacy mbedtls_ecdh_* 被整体移除，
 * ECDH 只剩 PSA key-derivation API；CCM/ECP/ECDSA 的 legacy 接口仍在
 * （头文件搬进 mbedtls/private/）。本文件按 TF_PSA_CRYPTO 版本分两条路：
 *   - 3.x / legacy：mbedtls_ecdh_*（老工程、IDF v5.5）
 *   - 4.x / TF-PSA：psa_key_derivation_*（IDF v6.0+，含经典 ESP32）
 * 两条路对外暴露同一组 miot_crypto_ops_t，SDK 核心无感知。 */
#if __has_include("tf-psa-crypto/build_info.h")
#include "tf-psa-crypto/build_info.h"
#endif
/* TF-PSA-Crypto 1.x（= mbedTLS 4.x，IDF v6.0+）才有 PSA key agreement；
 * 旧版（IDF v5.5 / mbedTLS 3.x）走 legacy mbedtls_ecdh_*。 */
#if defined(TF_PSA_CRYPTO_VERSION_MAJOR) && TF_PSA_CRYPTO_VERSION_MAJOR >= 1
#define MIOT_PORT_USE_PSA 1
#include "psa/crypto.h"
#include "mbedtls/private/ccm.h"
#include "mbedtls/private/ecp.h"
#include "mbedtls/private/ecdsa.h"
#include "mbedtls/private/sha256.h"
#else
#include "mbedtls/ccm.h"
#include "mbedtls/ecp.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/sha256.h"
#endif
#include "esp_random.h"
#include <string.h>

/* 4.x 去掉了 MBEDTLS_PRIVATE 包装，3.x 需要它；统一给个宏 */
#ifndef MBEDTLS_PRIVATE
#define MBEDTLS_PRIVATE(x) x
#endif

/* ECP 的点乘 RNG。原实现传 mbedtls_ctr_drbg_random + NULL 上下文，
 * 一旦真走到那条路径就是空指针解引用；这里直接用硬件随机数。 */
static int esp_rng(void *p, uint8_t *out, size_t len)
{
    (void)p;
    esp_fill_random(out, len);
    return 0;
}

#ifdef MIOT_PORT_USE_PSA
/* ================= TF-PSA (mbedTLS 4.x) 后端 =================
 * legacy mbedtls_ecdh_* 在 4.x 被移除，ECDH 改走 PSA key derivation：
 *   keygen  = psa_generate_key(ECDH key pair, SECP256R1) + psa_export_public_key
 *   shared  = psa_key_derivation_setup(ECDH) → input_bytes(peer pubkey)
 *             → key_agreement(dev key) → output_bytes(32)
 * HMAC/AES-CCM/ECDSA 仍走 legacy 接口（4.x 保留在 mbedtls/private/ 下）。
 * 私钥句柄是 volatile 的 PSA key slot，掉电不保存 —— 与 legacy 版语义一致，
 * 每次启动重新生成（绑定身份本身存 NVS，不依赖私钥持久化）。 */

typedef struct {
    mbedtls_svc_key_id_t dev_key;   /* ECDH key pair slot */
    int ready;
} psa_ecdh_ctx_t;

static psa_ecdh_ctx_t s_psa_ecdh;

static int psa_hmac_sha256(void *ctx, const uint8_t *key, size_t klen,
                           const uint8_t *data, size_t dlen, uint8_t out[32])
{
    (void)ctx;
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return mbedtls_md_hmac(md, key, klen, data, dlen, out);
}

static int psa_aes_ccm(void *ctx, int enc, const uint8_t key[16], const uint8_t nonce[12],
                       const uint8_t *aad, size_t aad_len,
                       const uint8_t *in, size_t len, uint8_t *out, uint8_t tag[4])
{
    (void)ctx;
    mbedtls_ccm_context c;
    mbedtls_ccm_init(&c);
    int rc = mbedtls_ccm_setkey(&c, MBEDTLS_CIPHER_ID_AES, key, 128);
    if (rc == 0) {
        if (enc) {
            rc = mbedtls_ccm_encrypt_and_tag(&c, len, nonce, 12, aad, aad_len,
                                             in, out, tag, 4);
        } else {
            rc = mbedtls_ccm_auth_decrypt(&c, len, nonce, 12, aad, aad_len,
                                          in, out, tag, 4);
        }
    }
    mbedtls_ccm_free(&c);
    return rc;
}

static int psa_ecdh_keygen(void *ctx, uint8_t pubkey64[64])
{
    psa_ecdh_ctx_t *p = (psa_ecdh_ctx_t *)ctx;
    if (p->ready) return 0;          /* 密钥对只生成一次（预生成，见 app_main） */

    psa_key_attributes_t attr = psa_key_attributes_init();
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DERIVE);
    psa_set_key_lifetime(&attr, PSA_KEY_LIFETIME_VOLATILE);

    mbedtls_svc_key_id_t key = MBEDTLS_SVC_KEY_ID_INIT;
    psa_status_t st = psa_generate_key(&attr, &key);
    if (st != PSA_SUCCESS) return -1;

    /* PSA 导出的是 uncompressed point（0x04||X||Y，65B）；
     * SDK 要的是裸 X||Y（64B），去掉前缀即可。 */
    uint8_t pub[65];
    size_t plen = 0;
    st = psa_export_public_key(key, pub, sizeof(pub), &plen);
    if (st != PSA_SUCCESS || plen != 65 || pub[0] != 0x04) {
        psa_destroy_key(key);
        return -1;
    }
    memcpy(pubkey64, pub + 1, 64);
    p->dev_key = key;
    p->ready = 1;
    return 0;
}

static int psa_ecdh_shared(void *ctx, const uint8_t app_pubkey64[64], uint8_t secret[32])
{
    psa_ecdh_ctx_t *p = (psa_ecdh_ctx_t *)ctx;
    if (!p->ready) return -1;

    /* App 公钥是裸 X||Y（64B），PSA 要 uncompressed point（0x04||X||Y，65B） */
    uint8_t peer[65];
    peer[0] = 0x04;
    memcpy(peer + 1, app_pubkey64, 64);

    size_t olen = 0;
    psa_status_t st = psa_raw_key_agreement(PSA_ALG_ECDH, p->dev_key,
                                            peer, sizeof(peer),
                                            secret, 32, &olen);
    return (st == PSA_SUCCESS && olen == 32) ? 0 : -1;
}

/* legacy PSK 的 0x04 dev_sign：SHA256 摘要后 ECDSA 签名，r||s 各 32B。
 * PSA 的 psa_sign_hash 输出 DER，这里转成裸 r||s（PSK 帧要的就是这个格式）。 */
static int psa_ecdsa_sign(void *ctx, const uint8_t *msg, size_t len, uint8_t sig64[64])
{
    psa_ecdh_ctx_t *p = (psa_ecdh_ctx_t *)ctx;
    if (!p->ready) return -1;

    uint8_t digest[32];
    if (mbedtls_sha256(msg, len, digest, 0) != 0) return -1;

    uint8_t der[72];
    size_t der_len = 0;
    psa_status_t st = psa_sign_hash(p->dev_key, PSA_ALG_ECDSA(PSA_ALG_SHA_256),
                                    digest, sizeof(digest), der, sizeof(der), &der_len);
    if (st != PSA_SUCCESS) return -1;

    /* DER: 0x30 len 0x02 rlen r 0x02 slen s —— 拆出 r/s 补零到 32B */
    if (der_len < 8 || der[0] != 0x30) return -1;
    size_t i = 2;
    if (der[i++] != 0x02) return -1;
    size_t rlen = der[i++];
    if (i + rlen > der_len) return -1;
    memset(sig64, 0, 32);
    size_t roff = 32 - rlen;
    memcpy(sig64 + roff, der + i, rlen);
    i += rlen;
    if (der[i++] != 0x02) return -1;
    size_t slen = der[i++];
    if (i + slen > der_len) return -1;
    memset(sig64 + 32, 0, 32);
    size_t soff = 32 - slen;
    memcpy(sig64 + 32 + soff, der + i, slen);
    return 0;
}

static const miot_crypto_ops_t s_psa_crypto = {
    .ctx          = &s_psa_ecdh,
    .hmac_sha256  = psa_hmac_sha256,
    .aes_ccm      = psa_aes_ccm,
    .ecdh_keygen  = psa_ecdh_keygen,
    .ecdh_shared  = psa_ecdh_shared,
    .ecdsa_sign   = psa_ecdsa_sign,
};

void miot_port_esp32_crypto_init(void)
{
    psa_crypto_init();
    miot_crypto_set_ops(&s_psa_crypto);
}

#else /* ================= legacy mbedTLS 3.x 后端 ================= */

/* ---- ECDH 后端上下文：持有设备私钥 ---- */
typedef struct {
    mbedtls_ecp_group grp;
    mbedtls_mpi d;              /* 私钥 */
    mbedtls_ecp_point Q;        /* 设备公钥 */
    int ready;
} ecdh_ctx_t;

static ecdh_ctx_t s_ecdh;

static int esp_hmac_sha256(void *ctx, const uint8_t *key, size_t klen,
                           const uint8_t *data, size_t dlen, uint8_t out[32])
{
    (void)ctx;
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return mbedtls_md_hmac(md, key, klen, data, dlen, out);
}

static int esp_aes_ccm(void *ctx, int enc, const uint8_t key[16], const uint8_t nonce[12],
                       const uint8_t *aad, size_t aad_len,
                       const uint8_t *in, size_t len, uint8_t *out, uint8_t tag[4])
{
    (void)ctx;
    mbedtls_ccm_context c;
    mbedtls_ccm_init(&c);
    int rc = mbedtls_ccm_setkey(&c, MBEDTLS_CIPHER_ID_AES, key, 128);
    if (rc == 0) {
        if (enc) {
            rc = mbedtls_ccm_encrypt_and_tag(&c, len, nonce, 12, aad, aad_len,
                                             in, out, tag, 4);
        } else {
            rc = mbedtls_ccm_auth_decrypt(&c, len, nonce, 12, aad, aad_len,
                                          in, out, tag, 4);
        }
    }
    mbedtls_ccm_free(&c);
    return rc;
}

static int esp_ecdh_keygen(void *ctx, uint8_t pubkey64[64])
{
    ecdh_ctx_t *e = (ecdh_ctx_t *)ctx;
    if (!e->ready) {
        mbedtls_ecp_group_init(&e->grp);
        mbedtls_mpi_init(&e->d);
        mbedtls_ecp_point_init(&e->Q);
        if (mbedtls_ecp_group_load(&e->grp, MBEDTLS_ECP_DP_SECP256R1) != 0) return -1;
        e->ready = 1;
    }
    /* 密钥对只生成一次（预生成：ESP32-C3 上 ~390ms，放在 a2 处理里
     * 会导致 device info 迟到、App 以 -51 断开 —— 固件 v15 实测） */
    if (mbedtls_ecp_gen_keypair(&e->grp, &e->d, &e->Q, esp_rng, NULL) != 0)
        return -1;
    return mbedtls_mpi_write_binary(&e->Q.MBEDTLS_PRIVATE(X), pubkey64, 32) |
           mbedtls_mpi_write_binary(&e->Q.MBEDTLS_PRIVATE(Y), pubkey64 + 32, 32);
}

static int esp_ecdh_shared(void *ctx, const uint8_t app_pubkey64[64], uint8_t secret[32])
{
    ecdh_ctx_t *e = (ecdh_ctx_t *)ctx;
    if (!e->ready) return -1;

    mbedtls_ecp_point qapp;
    mbedtls_ecp_point_init(&qapp);
    mbedtls_mpi z;
    mbedtls_mpi_init(&z);

    uint8_t pt65[65];
    pt65[0] = 0x04;
    memcpy(pt65 + 1, app_pubkey64, 64);

    int rc = mbedtls_ecp_point_read_binary(&e->grp, &qapp, pt65, sizeof(pt65));
    if (rc == 0) rc = mbedtls_ecp_check_pubkey(&e->grp, &qapp);
    if (rc == 0) rc = mbedtls_ecdh_compute_shared(&e->grp, &z, &qapp, &e->d, esp_rng, NULL);
    if (rc == 0) rc = mbedtls_mpi_write_binary(&z, secret, 32);

    mbedtls_mpi_free(&z);
    mbedtls_ecp_point_free(&qapp);
    return rc;
}

/* legacy PSK 的 0x04 dev_sign：用设备 ECDH 私钥对 SHA256(msg) 签名。
 * 直接用 mbedtls_ecdsa_sign 拿 r/s 两个 MPI（该 API 在 mbedTLS 2.x / 3.x
 * 都在，且省掉 DER 编解码往返），再写成 32+32 裸数据 —— PSK 帧要的就是这个格式。 */
static int esp_ecdsa_sign(void *ctx, const uint8_t *msg, size_t len, uint8_t sig64[64])
{
    ecdh_ctx_t *e = (ecdh_ctx_t *)ctx;
    /* mbedTLS 4.x 的 mbedtls_ecp_group 已不透明，判断就绪只能看 ready 标志 */
    if (!e->ready) return -1;

    uint8_t digest[32];
    if (mbedtls_sha256(msg, len, digest, 0) != 0) return -1;

    mbedtls_mpi r, s;
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    int rc = mbedtls_ecdsa_sign(&e->grp, &r, &s, &e->d, digest, sizeof(digest),
                                esp_rng, NULL);   /* IDF6 未开 CTR_DRBG，统一用硬件随机 */
    if (rc == 0) rc = mbedtls_mpi_write_binary(&r, sig64, 32);
    if (rc == 0) rc = mbedtls_mpi_write_binary(&s, sig64 + 32, 32);
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    return rc;
}

static const miot_crypto_ops_t s_esp_crypto = {
    .ctx          = &s_ecdh,
    .hmac_sha256  = esp_hmac_sha256,
    .aes_ccm      = esp_aes_ccm,
    .ecdh_keygen  = esp_ecdh_keygen,
    .ecdh_shared  = esp_ecdh_shared,
    .ecdsa_sign   = esp_ecdsa_sign,
};

void miot_port_esp32_crypto_init(void)
{
    miot_crypto_set_ops(&s_esp_crypto);
}

#endif /* MIOT_PORT_USE_PSA */
