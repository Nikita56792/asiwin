/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * test_vault.c - Unit & RFC Test Vector Verification Suite for hv_win_vault
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hv_win_vault.h"

static int g_tests_run = 0;
static int g_tests_passed = 0;
static int g_assertions = 0;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        g_assertions++;                                                                         \
        if (!(cond)) {                                                                          \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                     \
            exit(1);                                                                            \
        }                                                                                       \
    } while (0)

#define RUN_TEST(fn)                                                                            \
    do {                                                                                        \
        g_tests_run++;                                                                          \
        fn();                                                                                   \
        g_tests_passed++;                                                                       \
        printf("[PASS] %s\n", #fn);                                                             \
    } while (0)

/* ==========================================================================
 * Compact Sparse Mock 64 MiB Vault Partition Block Backend
 * ========================================================================== */

#define MOCK_MAX_BLOCKS 256u

typedef struct mock_vault_disk {
    uint64_t lba_map[MOCK_MAX_BLOCKS];
    uint8_t  data[MOCK_MAX_BLOCKS][HV_VAULT_LBA_SIZE];
    uint32_t used_blocks;

    /* Power-cut fault injection */
    bool     inject_cut;
    uint32_t cut_on_write_call; /* 1-based write call to tear */
    uint32_t cut_byte_offset;   /* Write only first N bytes then fail */
    uint32_t write_calls;
} mock_vault_disk_t;

static int disk_find_block(const mock_vault_disk_t *d, uint64_t rel_lba)
{
    for (uint32_t i = 0; i < d->used_blocks; i++) {
        if (d->lba_map[i] == rel_lba) {
            return (int)i;
        }
    }
    return -1;
}

static int disk_alloc_block(mock_vault_disk_t *d, uint64_t rel_lba)
{
    int idx = disk_find_block(d, rel_lba);
    if (idx >= 0) {
        return idx;
    }
    CHECK(d->used_blocks < MOCK_MAX_BLOCKS);
    idx = (int)d->used_blocks++;
    d->lba_map[idx] = rel_lba;
    memset(d->data[idx], 0, HV_VAULT_LBA_SIZE);
    return idx;
}

static bool mock_read_lbas(void *ctx, uint64_t rel_lba, uint32_t count, uint8_t *dst)
{
    mock_vault_disk_t *d = (mock_vault_disk_t *)ctx;
    if (rel_lba + count > HV_VAULT_PARTITION_LBAS) {
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        int idx = disk_find_block(d, rel_lba + i);
        if (idx < 0) {
            memset(&dst[(size_t)i * HV_VAULT_LBA_SIZE], 0, HV_VAULT_LBA_SIZE);
        } else {
            memcpy(&dst[(size_t)i * HV_VAULT_LBA_SIZE], d->data[idx], HV_VAULT_LBA_SIZE);
        }
    }
    return true;
}

static bool mock_write_lbas(void *ctx, uint64_t rel_lba, uint32_t count, const uint8_t *src)
{
    mock_vault_disk_t *d = (mock_vault_disk_t *)ctx;
    if (rel_lba + count > HV_VAULT_PARTITION_LBAS) {
        return false;
    }
    d->write_calls++;
    if (d->inject_cut && d->write_calls == d->cut_on_write_call) {
        /* Tear the write at cut_byte_offset inside the write span */
        size_t total_bytes = (size_t)count * HV_VAULT_LBA_SIZE;
        size_t partial = (d->cut_byte_offset < total_bytes) ? d->cut_byte_offset : total_bytes;
        size_t done = 0u;
        for (uint32_t i = 0; i < count && done < partial; i++) {
            int idx = disk_alloc_block(d, rel_lba + i);
            size_t take = (partial - done < HV_VAULT_LBA_SIZE) ? (partial - done) : HV_VAULT_LBA_SIZE;
            memcpy(d->data[idx], &src[(size_t)i * HV_VAULT_LBA_SIZE], take);
            done += take;
        }
        return false; /* Simulated sudden power loss! */
    }
    for (uint32_t i = 0; i < count; i++) {
        int idx = disk_alloc_block(d, rel_lba + i);
        memcpy(d->data[idx], &src[(size_t)i * HV_VAULT_LBA_SIZE], HV_VAULT_LBA_SIZE);
    }
    return true;
}

static bool mock_flush(void *ctx)
{
    (void)ctx;
    return true;
}

static const hv_vault_blk_ops_t g_disk_ops = {
    .read_lbas = mock_read_lbas,
    .write_lbas = mock_write_lbas,
    .flush = mock_flush,
};

static hv_vault_machine_id_t make_m4_machine_id(void)
{
    hv_vault_machine_id_t mid;
    memset(&mid, 0, sizeof(mid));
    mid.ecid = 0x001A2B3C4D5E6F70ULL;
    mid.die_id = 0x9988776655443322ULL;
    mid.board_id = 0x00000018u; /* J715 */
    memcpy(mid.serial, "ASWTESTSER01", 12u);
    mid.serial_len = 12u;
    memcpy(mid.product, "Mac16,13", 8u);
    mid.product_len = 8u;
    return mid;
}

/* ==========================================================================
 * 1. Official Cryptographic Test Vectors (FIPS 180-4, RFC 4231, RFC 5869, RFC 8439)
 * ========================================================================== */

static void test_sha256_hmac_hkdf_vectors(void)
{
    /* CRC-32 */
    CHECK(hv_vault_crc32("123456789", 9u) == 0xCBF43926u);

    /* SHA-256("") */
    const uint8_t sha_empty[32] = {
        0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
        0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
    };
    uint8_t digest[32];
    hv_sha256("", 0u, digest);
    CHECK(memcmp(digest, sha_empty, 32u) == 0);

    /* SHA-256("abc") */
    const uint8_t sha_abc[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    hv_sha256("abc", 3u, digest);
    CHECK(memcmp(digest, sha_abc, 32u) == 0);

    /* SHA-256 2-block vector */
    const char *msg2 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    const uint8_t sha_msg2[32] = {
        0x24,0x8d,0x6a,0x61,0xd2,0x06,0x38,0xb8,0xe5,0xc0,0x26,0x93,0x0c,0x3e,0x60,0x39,
        0xa3,0x3c,0xe4,0x59,0x64,0xff,0x21,0x67,0xf6,0xec,0xed,0xd4,0x19,0xdb,0x06,0xc1
    };
    hv_sha256(msg2, strlen(msg2), digest);
    CHECK(memcmp(digest, sha_msg2, 32u) == 0);

    /* RFC 4231 HMAC-SHA256 Test Case 1 */
    uint8_t key1[20];
    memset(key1, 0x0bu, sizeof(key1));
    const uint8_t hmac_tc1[32] = {
        0xb0,0x34,0x4c,0x61,0xd8,0xdb,0x38,0x53,0x5c,0xa8,0xaf,0xce,0xaf,0x0b,0xf1,0x2b,
        0x88,0x1d,0xc2,0x00,0xc9,0x83,0x3d,0xa7,0x26,0xe9,0x37,0x6c,0x2e,0x32,0xcf,0xf7
    };
    hv_hmac_sha256(key1, sizeof(key1), (const uint8_t *)"Hi There", 8u, digest);
    CHECK(memcmp(digest, hmac_tc1, 32u) == 0);

    /* RFC 4231 HMAC-SHA256 Test Case 2 */
    const uint8_t hmac_tc2[32] = {
        0x5b,0xdc,0xc1,0x46,0xbf,0x60,0x75,0x4e,0x6a,0x04,0x24,0x26,0x08,0x95,0x75,0xc7,
        0x5a,0x00,0x3f,0x08,0x9d,0x27,0x39,0x83,0x9d,0xec,0x58,0xb9,0x64,0xec,0x38,0x43
    };
    hv_hmac_sha256((const uint8_t *)"Jefe", 4u,
                   (const uint8_t *)"what do ya want for nothing?", 28u, digest);
    CHECK(memcmp(digest, hmac_tc2, 32u) == 0);

    /* RFC 5869 HKDF-SHA256 Test Case 1 */
    uint8_t ikm[22];
    memset(ikm, 0x0bu, sizeof(ikm));
    const uint8_t salt[13] = {
        0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c
    };
    const uint8_t info[10] = {
        0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9
    };
    const uint8_t expected_prk[32] = {
        0x07,0x77,0x09,0x36,0x2c,0x2e,0x32,0xdf,0x0d,0xdc,0x3f,0x0d,0xc4,0x7b,0xba,0x63,
        0x90,0xb6,0xc7,0x3b,0xb5,0x0f,0x9c,0x31,0x22,0xec,0x84,0x4a,0xd7,0xc2,0xb3,0xe5
    };
    const uint8_t expected_okm[42] = {
        0x3c,0xb2,0x5f,0x25,0xfa,0xac,0xd5,0x7a,0x90,0x43,0x4f,0x64,0xd0,0x36,0x2f,0x2a,
        0x2d,0x2d,0x0a,0x90,0xcf,0x1a,0x5a,0x4c,0x5d,0xb0,0x2d,0x56,0xec,0xc4,0xc5,0xbf,
        0x34,0x00,0x72,0x08,0xd5,0xb8,0x87,0x18,0x58,0x65
    };
    uint8_t prk[32], okm[42];
    hv_hkdf_sha256_extract(salt, sizeof(salt), ikm, sizeof(ikm), prk);
    CHECK(memcmp(prk, expected_prk, 32u) == 0);
    CHECK(hv_hkdf_sha256(salt, sizeof(salt), ikm, sizeof(ikm), info, sizeof(info), okm, 42u));
    CHECK(memcmp(okm, expected_okm, 42u) == 0);
}

static void test_rfc8439_chacha20_poly1305_vectors(void)
{
    /* RFC 8439 Section 2.3.2 ChaCha20 Block Function */
    uint8_t key232[32];
    for (uint32_t i = 0; i < 32u; i++) {
        key232[i] = (uint8_t)i;
    }
    const uint8_t nonce232[12] = {
        0x00,0x00,0x00,0x09, 0x00,0x00,0x00,0x4a, 0x00,0x00,0x00,0x00
    };
    const uint8_t expected_blk[64] = {
        0x10,0xf1,0xe7,0xe4,0xd1,0x3b,0x59,0x15,0x50,0x0f,0xdd,0x1f,0xa3,0x20,0x71,0xc4,
        0xc7,0xd1,0xf4,0xc7,0x33,0xc0,0x68,0x03,0x04,0x22,0xaa,0x9a,0xc3,0xd4,0x6c,0x4e,
        0xd2,0x82,0x64,0x46,0x07,0x9f,0xaa,0x09,0x14,0xc2,0xd7,0x05,0xd9,0x8b,0x02,0xa2,
        0xb5,0x12,0x9c,0xd1,0xde,0x16,0x4e,0xb9,0xcb,0xd0,0x83,0xe8,0xa2,0x50,0x3c,0x4e
    };
    uint8_t blk[64];
    hv_chacha20_block(key232, 1u, nonce232, blk);
    CHECK(memcmp(blk, expected_blk, 64u) == 0);

    /* RFC 8439 Section 2.5.2 Poly1305 MAC */
    const uint8_t poly_key[32] = {
        0x85,0xd6,0xbe,0x78,0x57,0x55,0x6d,0x33,0x7f,0x44,0x52,0xfe,0x42,0xd5,0x06,0xa8,
        0x01,0x03,0x80,0x8a,0xfb,0x0d,0xb2,0xfd,0x4a,0xbf,0xf6,0xaf,0x41,0x49,0xf5,0x1b
    };
    const char *poly_msg = "Cryptographic Forum Research Group";
    const uint8_t expected_poly_tag[16] = {
        0xa8,0x06,0x1d,0xc1,0x30,0x51,0x36,0xc6,0xc2,0x2b,0x8b,0xaf,0x0c,0x01,0x27,0xa9
    };
    uint8_t tag[16];
    hv_poly1305_mac(poly_key, (const uint8_t *)poly_msg, strlen(poly_msg), tag);
    CHECK(memcmp(tag, expected_poly_tag, 16u) == 0);

    /* RFC 8439 Section 2.8.2 AEAD_CHACHA20_POLY1305 */
    uint8_t aead_key[32];
    for (uint32_t i = 0; i < 32u; i++) {
        aead_key[i] = (uint8_t)(0x80u + i);
    }
    const uint8_t aead_nonce[12] = {
        0x07,0x00,0x00,0x00, 0x40,0x41,0x42,0x43, 0x44,0x45,0x46,0x47
    };
    const uint8_t aad[12] = {
        0x50,0x51,0x52,0x53, 0xc0,0xc1,0xc2,0xc3, 0xc4,0xc5,0xc6,0xc7
    };
    const char *pt =
        "Ladies and Gentlemen of the class of '99: "
        "If I could offer you only one tip for the future, sunscreen would be it.";
    const size_t pt_len = strlen(pt);
    CHECK(pt_len == 114u);

    const uint8_t expected_ct[114] = {
        0xd3,0x1a,0x8d,0x34,0x64,0x8e,0x60,0xdb,0x7b,0x86,0xaf,0xbc,0x53,0xef,0x7e,0xc2,
        0xa4,0xad,0xed,0x51,0x29,0x6e,0x08,0xfe,0xa9,0xe2,0xb5,0xa7,0x36,0xee,0x62,0xd6,
        0x3d,0xbe,0xa4,0x5e,0x8c,0xa9,0x67,0x12,0x82,0xfa,0xfb,0x69,0xda,0x92,0x72,0x8b,
        0x1a,0x71,0xde,0x0a,0x9e,0x06,0x0b,0x29,0x05,0xd6,0xa5,0xb6,0x7e,0xcd,0x3b,0x36,
        0x92,0xdd,0xbd,0x7f,0x2d,0x77,0x8b,0x8c,0x98,0x03,0xae,0xe3,0x28,0x09,0x1b,0x58,
        0xfa,0xb3,0x24,0xe4,0xfa,0xd6,0x75,0x94,0x55,0x85,0x80,0x8b,0x48,0x31,0xd7,0xbc,
        0x3f,0xf4,0xde,0xf0,0x8e,0x4b,0x7a,0x9d,0xe5,0x76,0xd2,0x65,0x86,0xce,0xc6,0x4b,
        0x61,0x16
    };
    const uint8_t expected_aead_tag[16] = {
        0x1a,0xe1,0x0b,0x59,0x4f,0x09,0xe2,0x6a,0x7e,0x90,0x2e,0xcb,0xd0,0x60,0x06,0x91
    };

    uint8_t ct[114], dec[114];
    CHECK(hv_chacha20_poly1305_seal(aead_key, aead_nonce, aad, sizeof(aad),
                                    (const uint8_t *)pt, pt_len, ct, tag));
    CHECK(memcmp(ct, expected_ct, pt_len) == 0);
    CHECK(memcmp(tag, expected_aead_tag, 16u) == 0);

    CHECK(hv_chacha20_poly1305_open(aead_key, aead_nonce, aad, sizeof(aad),
                                    ct, pt_len, tag, dec));
    CHECK(memcmp(dec, pt, pt_len) == 0);

    /* Bit flip in ciphertext, AAD, or tag MUST fail open & zero output! */
    ct[50] ^= 0x01u;
    CHECK(!hv_chacha20_poly1305_open(aead_key, aead_nonce, aad, sizeof(aad),
                                     ct, pt_len, tag, dec));
    for (size_t i = 0; i < pt_len; i++) {
        CHECK(dec[i] == 0u);
    }
    ct[50] ^= 0x01u;

    tag[15] ^= 0x80u;
    CHECK(!hv_chacha20_poly1305_open(aead_key, aead_nonce, aad, sizeof(aad),
                                     ct, pt_len, tag, dec));
}

/* ==========================================================================
 * 2. Vault Key Derivation, Domain Separation, Ping-Pong Commit & Recovery
 * ========================================================================== */

static hv_vault_ctx_t g_vctx1;
static hv_vault_ctx_t g_vctx2;
static mock_vault_disk_t g_disk;

static void test_machine_bound_key_separation(void)
{
    memset(&g_disk, 0, sizeof(g_disk));
    hv_vault_machine_id_t m1 = make_m4_machine_id();
    hv_vault_machine_id_t m2 = m1;
    m2.ecid ^= 1ULL; /* 1-bit ECID change */

    CHECK(hv_vault_init(&g_vctx1, &m1, &g_disk_ops, &g_disk) == HV_VAULT_OK);
    CHECK(hv_vault_init(&g_vctx2, &m2, &g_disk_ops, &g_disk) == HV_VAULT_OK);

    /* Master keys must differ across machines */
    CHECK(memcmp(g_vctx1.master_key, g_vctx2.master_key, HV_VAULT_KEY_BYTES) != 0);

    /* All 3 domain subkeys must be pairwise distinct */
    CHECK(memcmp(g_vctx1.domains[0].key, g_vctx1.domains[1].key, HV_VAULT_KEY_BYTES) != 0);
    CHECK(memcmp(g_vctx1.domains[0].key, g_vctx1.domains[2].key, HV_VAULT_KEY_BYTES) != 0);
    CHECK(memcmp(g_vctx1.domains[1].key, g_vctx1.domains[2].key, HV_VAULT_KEY_BYTES) != 0);

    /* Commit on Machine 1 -> Machine 2 MUST fail AEAD auth */
    const uint8_t secret[32] = "FTPM_SRK_SEALED_KEY_MATERIAL_V1";
    uint64_t ep = 0ULL;
    CHECK(hv_vault_commit(&g_vctx1, HV_VAULT_DOMAIN_FTPM_NV, secret, sizeof(secret), &ep) == HV_VAULT_OK);
    CHECK(ep == 1ULL);

    uint8_t out[64];
    size_t out_len = 0u;
    CHECK(hv_vault_load(&g_vctx2, HV_VAULT_DOMAIN_FTPM_NV, out, sizeof(out), &out_len, NULL, NULL) ==
          HV_VAULT_ERR_AUTH_FAILED);

    hv_vault_wipe(&g_vctx1);
    hv_vault_wipe(&g_vctx2);
}

static void test_ab_ping_pong_power_cut_and_rollback(void)
{
    memset(&g_disk, 0, sizeof(g_disk));
    hv_vault_machine_id_t m = make_m4_machine_id();
    CHECK(hv_vault_init(&g_vctx1, &m, &g_disk_ops, &g_disk) == HV_VAULT_OK);
    CHECK(hv_vault_format_superblock(&g_vctx1) == HV_VAULT_OK);
    CHECK(hv_vault_verify_superblock(&g_vctx1) == HV_VAULT_OK);

    /* Corrupt Superblock A -> Superblock B must still verify */
    int sb_idx = disk_find_block(&g_disk, HV_VAULT_SUPERBLOCK_A_LBA);
    CHECK(sb_idx >= 0);
    g_disk.data[sb_idx][0] ^= 0xFFu;
    CHECK(hv_vault_verify_superblock(&g_vctx1) == HV_VAULT_OK);

    /* Multi-block payload (10 KiB -> spans 3 LBAs) ping-pong commits */
    static uint8_t p1[10240];
    static uint8_t p2[10240];
    static uint8_t p3[10240];
    static uint8_t got[10240];
    for (size_t i = 0; i < sizeof(p1); i++) {
        p1[i] = (uint8_t)((i * 7u + 1u) & 0xFFu);
        p2[i] = (uint8_t)((i * 13u + 3u) & 0xFFu);
        p3[i] = (uint8_t)((i * 29u + 9u) & 0xFFu);
    }

    uint64_t ep = 0ULL;
    CHECK(hv_vault_commit(&g_vctx1, HV_VAULT_DOMAIN_UEFI_NVRAM, p1, sizeof(p1), &ep) == HV_VAULT_OK);
    CHECK(ep == 1ULL);
    CHECK(hv_vault_commit(&g_vctx1, HV_VAULT_DOMAIN_UEFI_NVRAM, p2, sizeof(p2), &ep) == HV_VAULT_OK);
    CHECK(ep == 2ULL);

    /* Simulate sudden power cut partway through committing p3 (epoch 3) into Slot 0 */
    g_disk.inject_cut = true;
    g_disk.write_calls = 0u;
    g_disk.cut_on_write_call = 2u; /* Tear the header block write! */
    g_disk.cut_byte_offset = 64u;
    CHECK(hv_vault_commit(&g_vctx1, HV_VAULT_DOMAIN_UEFI_NVRAM, p3, sizeof(p3), &ep) == HV_VAULT_ERR_IO);
    g_disk.inject_cut = false;

    /* Cold reboot recovery into fresh ctx MUST transparently recover p2 (epoch 2, slot 1)! */
    CHECK(hv_vault_init(&g_vctx2, &m, &g_disk_ops, &g_disk) == HV_VAULT_OK);
    size_t got_len = 0u;
    uint64_t got_ep = 0ULL;
    uint32_t got_slot = 99u;
    CHECK(hv_vault_load(&g_vctx2, HV_VAULT_DOMAIN_UEFI_NVRAM, got, sizeof(got),
                        &got_len, &got_ep, &got_slot) == HV_VAULT_OK);
    CHECK(got_len == sizeof(p2));
    CHECK(got_ep == 2ULL);
    CHECK(got_slot == 1u);
    CHECK(memcmp(got, p2, sizeof(p2)) == 0);

    /* Now commit p3 cleanly -> epoch 3 in slot 0 */
    CHECK(hv_vault_commit(&g_vctx2, HV_VAULT_DOMAIN_UEFI_NVRAM, p3, sizeof(p3), &ep) == HV_VAULT_OK);
    CHECK(ep == 3ULL);

    /* Rollback attack: attacker erases Slot 0 (epoch 3), leaving valid Slot 1 (epoch 2),
     * while EL2 knows min_known_epoch = 3 -> MUST reject with HV_VAULT_ERR_ROLLBACK! */
    uint64_t slot0_lba = 0ULL;
    uint32_t cap = 0u;
    CHECK(hv_vault_get_slot_lba(HV_VAULT_DOMAIN_UEFI_NVRAM, 0u, &slot0_lba, &cap));
    int s0_idx = disk_find_block(&g_disk, slot0_lba);
    CHECK(s0_idx >= 0);
    memset(g_disk.data[s0_idx], 0, HV_VAULT_LBA_SIZE);

    CHECK(hv_vault_load(&g_vctx2, HV_VAULT_DOMAIN_UEFI_NVRAM, got, sizeof(got),
                        &got_len, &got_ep, &got_slot) == HV_VAULT_ERR_ROLLBACK);

    /* Also verify external min_epoch cannot be lowered */
    CHECK(hv_vault_set_min_epoch(&g_vctx2, HV_VAULT_DOMAIN_UEFI_NVRAM, 1ULL) == HV_VAULT_ERR_ROLLBACK);

    hv_vault_wipe(&g_vctx1);
    hv_vault_wipe(&g_vctx2);
}

int main(void)
{
    RUN_TEST(test_sha256_hmac_hkdf_vectors);
    RUN_TEST(test_rfc8439_chacha20_poly1305_vectors);
    RUN_TEST(test_machine_bound_key_separation);
    RUN_TEST(test_ab_ping_pong_power_cut_and_rollback);

    printf("ALL VAULT TESTS PASSED: %d/%d tests (%d assertions)\n",
           g_tests_passed, g_tests_run, g_assertions);
    return 0;
}
