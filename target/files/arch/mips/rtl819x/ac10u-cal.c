// SPDX-License-Identifier: GPL-2.0-only
/* Radio calibration and MAC address from the Tenda "factory" flash sector. */
#include <linux/crc32.h>
#include <linux/etherdevice.h>
#include <linux/hex.h>
#include <linux/module.h>
#include <linux/mtd/mtd.h>
#include <linux/nvmem-provider.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>

#define CELL_LEN	0x640
#define MAC_OFF		(2 * CELL_LEN)
#define DATA_LEN	(MAC_OFF + ETH_ALEN)

/*
 * Factory sector: le32 CRC, 4 bytes unused here, then KEY=value lines ending in
 * a NUL. The CRC covers everything after the first 8 bytes. Same rules as
 * calibration.py in the RAM boot tool. Values are never printed.
 */
#define FACTORY_LEN	0x10000
#define FACTORY_HDR	8

static const char *factory_value(const char *text, const char *prefix,
				 const char *key, size_t *len)
{
	size_t p = strlen(prefix), k = strlen(key);

	while (*text) {
		const char *end = strchrnul(text, '\n');

		if (end - text > p + k && !memcmp(text, prefix, p) &&
		    !memcmp(text + p, key, k) && text[p + k] == '=') {
			text += p + k + 1;
			while (end > text && (end[-1] == '\r' || end[-1] == ' '))
				end--;
			*len = end - text;
			return text;
		}
		text = *end ? end + 1 : end;
	}
	return NULL;
}

static int factory_hex(const char *text, const char *prefix, const char *key,
		       u8 *dst, size_t count)
{
	size_t len;
	const char *v = factory_value(text, prefix, key, &len);

	if (!v || len != 2 * count)
		return -EINVAL;
	return hex2bin(dst, v, count);
}

static int factory_u8(const char *text, const char *prefix, const char *key,
		      u8 *dst, unsigned int max)
{
	unsigned int n = 0;
	size_t i, len;
	const char *v = factory_value(text, prefix, key, &len);

	if (!v || !len || len > 3)
		return -EINVAL;
	for (i = 0; i < len; i++) {
		if (v[i] < '0' || v[i] > '9')
			return -EINVAL;
		n = n * 10 + v[i] - '0';
	}
	if (!n || n > max)
		return -EINVAL;
	*dst = n;
	return 0;
}

static int factory_decode(const char *text, u8 *b5, u8 *b2)
{
	static const char * const t2[] = {
		"CCK_A", "CCK_B", "HT40_1S_A", "HT40_1S_B",
		"DIFF_HT40_2S", "DIFF_HT20", "DIFF_OFDM"
	};
	static const char w5[] = "HW_WLAN0_", w2[] = "HW_WLAN1_";
	char key[40];
	int i, ret;

	ret = factory_hex(text, w5, "WLAN_ADDR", b5, ETH_ALEN);
	if (!ret)
		ret = factory_u8(text, w5, "11N_XCAP", b5 + 149, 62);
	if (!ret)
		ret = factory_u8(text, w5, "11N_THER", b5 + 152, 254);
	if (!ret)
		ret = factory_hex(text, w2, "WLAN_ADDR", b2, ETH_ALEN);
	if (!ret)
		ret = factory_u8(text, w2, "11N_XCAP", b2 + 149, 62);
	if (!ret)
		ret = factory_u8(text, w2, "11N_THER", b2 + 152, 254);

	for (i = 0; i < ARRAY_SIZE(t2) && !ret; i++) {
		snprintf(key, sizeof(key), "TX_POWER_%s", t2[i]);
		ret = factory_hex(text, w2, key, b2 + 48 + 14 * i, 14);
	}
	if (!ret)
		ret = factory_hex(text, w5, "TX_POWER_5G_HT40_1S_A", b5 + 163, 196);
	if (!ret)
		ret = factory_hex(text, w5, "TX_POWER_DIFF_5G_20BW1S_OFDM1T_A", b5 + 1250, 14);
	if (!ret)
		ret = factory_hex(text, w5, "TX_POWER_DIFF_5G_40BW2S_20BW2S_A", b5 + 1264, 14);
	if (!ret)
		ret = factory_hex(text, w5, "TX_POWER_5G_HT40_1S_B", b5 + 359, 196);
	if (!ret)
		ret = factory_hex(text, w5, "TX_POWER_DIFF_5G_20BW1S_OFDM1T_B", b5 + 1474, 14);
	if (!ret)
		ret = factory_hex(text, w5, "TX_POWER_DIFF_5G_40BW2S_20BW2S_B", b5 + 1488, 14);
	return ret;
}

static int ac10u_load(struct device *dev, struct mtd_info *mtd, u8 *out)
{
	size_t got = 0;
	const char *text;
	u8 *raw;
	int ret;

	/* One spare zero byte terminates the text. */
	raw = vzalloc(FACTORY_LEN + 1);
	if (!raw)
		return -ENOMEM;
	text = (const char *)raw + FACTORY_HDR;
	ret = mtd_read(mtd, 0, FACTORY_LEN, &got, raw);
	if (!ret && got != FACTORY_LEN)
		ret = -EIO;
	if (!ret && (crc32_le(~0, raw + FACTORY_HDR, FACTORY_LEN - FACTORY_HDR) ^ ~0U) !=
		    get_unaligned_le32(raw))
		ret = -EBADMSG;
	if (!ret)
		ret = factory_hex(text, "HW_", "NIC0_ADDR", out + MAC_OFF, ETH_ALEN);
	if (!ret)
		ret = factory_decode(text, out, out + CELL_LEN);
	if (!ret && (!is_valid_ether_addr(out) || !is_valid_ether_addr(out + CELL_LEN) ||
		     !is_valid_ether_addr(out + MAC_OFF)))
		ret = -EINVAL;
	vfree(raw);
	return ret;
}

static int ac10u_read(void *priv, unsigned int off, void *dst, size_t len)
{
	if (off > DATA_LEN || len > DATA_LEN - off)
		return -EINVAL;
	memcpy(dst, (const u8 *)priv + off, len);
	return 0;
}

static int ac10u_probe(struct platform_device *pdev)
{
	static const u8 fallback[ETH_ALEN] = { 0x02, 0x77, 0x00, 0x10, 0x00, 0x01 };
	struct device *dev = &pdev->dev;
	struct nvmem_config cfg = {
		.dev = dev,
		.name = "ac10u-rf",
		.owner = THIS_MODULE,
		.read_only = true,
		.root_only = true,
		.stride = 1,
		.word_size = 1,
		.size = DATA_LEN,
		.reg_read = ac10u_read,
	};
	struct nvmem_device *nvmem;
	struct mtd_info *mtd;
	u8 *data;
	int ret;

	data = devm_kzalloc(dev, DATA_LEN, GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	mtd = get_mtd_device_nm("factory");
	if (IS_ERR(mtd))
		return dev_err_probe(dev, -EPROBE_DEFER, "waiting for the flash\n");
	ret = ac10u_load(dev, mtd, data);
	put_mtd_device(mtd);
	if (ret == -ENOMEM)
		return ret;
	if (ret) {
		/* Keep wired access. Zeroed records make both radios refuse to start. */
		memset(data, 0, DATA_LEN);
		memcpy(data + MAC_OFF, fallback, ETH_ALEN);
		dev_err(dev, "AC10U: bad factory data (%d), radios stay off\n", ret);
	}

	cfg.priv = data;
	nvmem = devm_nvmem_register(dev, &cfg);
	if (IS_ERR(nvmem))
		return dev_err_probe(dev, PTR_ERR(nvmem), "AC10U nvmem\n");
	if (!ret)
		dev_info(dev, "AC10U: radio records and MAC loaded from flash, CRC OK\n");
	return 0;
}

static const struct of_device_id ac10u_match[] = {
	{ .compatible = "tenda,ac10u-radio-data" },
	{}
};

static struct platform_driver ac10u_driver = {
	.probe = ac10u_probe,
	.driver = {
		.name = "ac10u-radio-data",
		.of_match_table = ac10u_match,
	},
};
builtin_platform_driver(ac10u_driver);
