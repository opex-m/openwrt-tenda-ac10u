// SPDX-License-Identifier: GPL-2.0-only
/*
 * Cryptography for protected management frames (802.11w), on top of the kernel
 * libraries: the SHA-256 KDF of IEEE 802.11, 12.7.1.6.2, and AES-128-CMAC.
 * The driver sources refer to this file but do not contain it. Their own CMAC
 * keeps the key schedule in static memory and does not compile any more.
 */
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <crypto/aes.h>
#include <crypto/sha2.h>

int omac1_aes_128(const unsigned char *key, const unsigned char *data, int data_len,
		  unsigned char *mac);
void rtk_sha256_prf(const unsigned char *key, size_t key_len, const char *label,
		    const unsigned char *data, size_t data_len,
		    unsigned char *buf, size_t buf_len);

void rtk_sha256_prf(const unsigned char *key, size_t key_len, const char *label,
		    const unsigned char *data, size_t data_len,
		    unsigned char *buf, size_t buf_len)
{
	struct hmac_sha256_ctx ctx;
	u8 hash[SHA256_DIGEST_SIZE], num[2];
	size_t pos, n;
	u16 i = 1;

	for (pos = 0; pos < buf_len; pos += n, i++) {
		n = min_t(size_t, buf_len - pos, sizeof(hash));
		hmac_sha256_init_usingrawkey(&ctx, key, key_len);
		put_unaligned_le16(i, num);
		hmac_sha256_update(&ctx, num, sizeof(num));
		hmac_sha256_update(&ctx, (const u8 *)label, strlen(label));
		hmac_sha256_update(&ctx, data, data_len);
		put_unaligned_le16(buf_len * 8, num);
		hmac_sha256_update(&ctx, num, sizeof(num));
		hmac_sha256_final(&ctx, hash);
		memcpy(buf + pos, hash, n);
	}
	memzero_explicit(hash, sizeof(hash));
}

static void cmac_double(u8 *k)
{
	u8 carry = k[0] >> 7;
	int i;

	for (i = 0; i < AES_BLOCK_SIZE - 1; i++)
		k[i] = k[i] << 1 | k[i + 1] >> 7;
	k[i] = k[i] << 1 ^ (carry ? 0x87 : 0);
}

int omac1_aes_128(const unsigned char *key, const unsigned char *data, int data_len,
		  unsigned char *mac)
{
	u8 sub[AES_BLOCK_SIZE] = {}, cbc[AES_BLOCK_SIZE] = {};
	struct crypto_aes_ctx ctx;
	int i;

	if (aes_expandkey(&ctx, key, AES_KEYSIZE_128))
		return -1;
	aes_encrypt(&ctx, sub, sub);
	cmac_double(sub);

	for (; data_len > AES_BLOCK_SIZE; data_len -= AES_BLOCK_SIZE, data += AES_BLOCK_SIZE) {
		for (i = 0; i < AES_BLOCK_SIZE; i++)
			cbc[i] ^= data[i];
		aes_encrypt(&ctx, cbc, cbc);
	}
	for (i = 0; i < data_len; i++)
		cbc[i] ^= data[i];
	if (data_len < AES_BLOCK_SIZE) {
		cbc[data_len] ^= 0x80;
		cmac_double(sub);
	}
	for (i = 0; i < AES_BLOCK_SIZE; i++)
		cbc[i] ^= sub[i];
	aes_encrypt(&ctx, mac, cbc);
	memzero_explicit(&ctx, sizeof(ctx));
	return 0;
}
