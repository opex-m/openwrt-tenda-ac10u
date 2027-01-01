#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Apply only AC10U changes to the pinned OpenWrt working tree."""
from pathlib import Path
import shutil
import sys

source = Path(__file__).resolve().parent
ref = Path(sys.argv[1])
rtl = Path("package/kernel/rtl8192cd")
for rel in ("Makefile", "src/Makefile"):
    name = rtl / rel
    raw = (ref / name).read_bytes()
    assert raw.count(b"CONFIG_SOC_RFE_TYPE_1") == 1, f"unexpected 8197F radio config in {rel}"
    new = raw.replace(b"CONFIG_SOC_RFE_TYPE_1", b"CONFIG_SOC_RFE_TYPE_5")
    # Kernel make runs in a copied source directory, not in the git checkout.
    # '&>' in the vendor check is a background job under Debian's /bin/sh.
    new = new.replace(b"&> /dev/null", b">/dev/null 2>&1")
    assert b"CONFIG_SOC_EXT_PA" in new and b"CONFIG_SOC_EXT_LNA" in new
    # Protected management frames (802.11w), required by WPA3. The port leaves them out,
    # then hostapd cannot set the group management key and stops the network.
    # DIRECT_HAPD_RSN_IE: announce the RSN element of hostapd. The driver otherwise writes its
    # own one, and WPA3 clients leave when the handshake does not repeat what was announced.
    old, add = ((b" -Wno-error\n", b" -DCONFIG_RTL_11W_SUPPORT -DDIRECT_HAPD_RSN_IE -Wno-error\n") if rel.startswith("src") else
                (b"\t\tCONFIG_BAND_2G_ON_WLAN0=y \\\n", b"\t\tCONFIG_BAND_2G_ON_WLAN0=y \\\n\t\tCONFIG_RTL_11W_SUPPORT=y \\\n"))
    assert new.count(old) == 1, f"{rel}: no place for 802.11w"
    new = new.replace(old, add)
    if new != name.read_bytes():
        name.write_bytes(new)

driver_name = rtl / "src/8192cd_osdep.c"
driver = (ref / driver_name).read_bytes()
assert b"defined(CONFIG_SOC_RFE_TYPE_5)" in driver
call = b"\t\trealtek_load_8197f_calibration(priv);"
assert driver.count(call)==1
driver=driver.replace(call, b"""\t{
        rc = realtek_load_8197f_calibration(priv);
        if (rc) {
            pr_err("AC10U: RTL8197F calibration failed: %d\\n", rc);
            goto err_out_iomap;
        }
        eth_hw_addr_set(priv->dev, priv->rtk->root_mac);
        pr_info("AC10U: calibrated netdev MAC applied\\n");
    }""")
driver=driver.replace(b'MODULE_LICENSE("GPL");',
    b'MODULE_LICENSE("GPL");\nMODULE_DESCRIPTION("RTL8197F integrated 2.4 GHz radio");')
if driver_name.read_bytes() != driver:
    driver_name.write_bytes(driver)
sha = rtl / "src/sha256.c"
if not sha.exists() or sha.read_bytes() != (source / sha).read_bytes():
    sha.write_bytes((source / sha).read_bytes())
print("Integrated 8197F selected: RFE5, external PA + LNA, 802.11w")

def patch_driver(rel, edits):
    data = (ref / rtl / rel).read_bytes()
    for old, new in edits:
        assert data.count(old) == 1, f"{rel}: expected one match, got {data.count(old)}"
        data = data.replace(old, new)
    if (rtl / rel).read_bytes() != data:
        (rtl / rel).write_bytes(data)

patch_driver("src/8192cd_aes.c", [
(b"#if defined(CONFIG_IEEE80211W) || defined(CONFIG_IEEE80211R)\n", b"#if 0\t/* CMAC: see sha256.c */\n"),
(b"\tprintk(\"frag2_len=%d\\n\",frag2_len);\n", b""),
# hostapd alternates between keys 4 and 5 when it renews them.
(b"\tBIP_data[offset++] = 0x04; // Key ID\n", b"\tBIP_data[offset++] = priv->pmib->dot11IGTKTable.keyid;\n"),
])
# The port assumes a 25 MHz crystal and package 97FS (ipTIME A2004MU). The stock
# AC10U driver reads both from the SoC. A wrong reference selection in
# AFE_CTRL5.REF_SEL moves the synthesizer out of the 2.4 GHz band.
patch_driver("src/8192cd_hw.c", [
(b"""            #ifdef CONFIG_PHY_EAT_40MHZ
    \t\tClkSel = XTAL_CLK_SEL_40M;
            #else\t
    \t\tClkSel = XTAL_CLK_SEL_25M;
            #endif
""", b"""            /* Boot strap 0x18000008 bit 24, set for a 40 MHz crystal. */
            ClkSel = (REG32(0xb8000008) & BIT(24)) ? XTAL_CLK_SEL_40M : XTAL_CLK_SEL_25M;
            pr_info("AC10U: 2.4 GHz crystal %d MHz from strap %08x\\n",
                    ClkSel == XTAL_CLK_SEL_40M ? 40 : 25, REG32(0xb8000008));
"""),
(b"""\t\tpanic_printk("[97F] A2004MU bonding type 97FS, PKG1\\n");
\t\todm_cmn_info_init(ODMPTR, ODM_CMNINFO_PACKAGE_TYPE, 1);
""", b"""\t\t/* Same decoding as rtl819x_bond_option() in the stock kernel. */
\t\tunsigned int bond = REG32(0xb800000c) & 0xf;
\t\tunsigned int pkg = 1;\t/* 97FS and unknown */

\t\tif (bond >= 4 && bond <= 6)
\t\t\tpkg = 2;\t/* 97FN */
\t\telse if (bond == 0)
\t\t\tpkg = 0;\t/* 97FB */
\t\tpr_info("AC10U: 97F bond option %x, package %u\\n", bond, pkg);
\t\todm_cmn_info_init(ODMPTR, ODM_CMNINFO_PACKAGE_TYPE, pkg);
"""),
])
# WPA3 clients choose key management 8 (SAE) or the newer 24 (SAE-EXT-KEY). The driver knows
# only 8 and refuses the association with 24, although hostapd handles both by itself.
patch_driver("src/8192cd_psk_hapd.c", [
(b"\t\tif(pDot11RSNIESuite->Type == DOT11_AuthKeyType_SAE)", b"\t\tif (pDot11RSNIESuite->Type == DOT11_AuthKeyType_SAE || pDot11RSNIESuite->Type == 24)"),
(b"\t\t\t\t&& pDot11RSNIESuite->Type != DOT11_AuthKeyType_SAE\n\t\t) {",
 b"\t\t\t\t&& pDot11RSNIESuite->Type != DOT11_AuthKeyType_SAE && pDot11RSNIESuite->Type != 24\n\t\t) {"),
])
patch_driver("src/8192cd_sme.c", [
(b"\tif( p != NULL && *(p+_ASOCREQ_RSN_AKM_type_IE_OFFSET_) == DOT11_AuthKeyType_SAE){",
 b"\tif (p && (p[_ASOCREQ_RSN_AKM_type_IE_OFFSET_] == DOT11_AuthKeyType_SAE || p[_ASOCREQ_RSN_AKM_type_IE_OFFSET_] == 24)) {"),
(b"""void rtl8192cd_1sec_timer(unsigned long task_priv)
{
\tstruct rtl8192cd_priv *priv = (struct rtl8192cd_priv *)task_priv;
""", b"""/* Radio health only. No frames, addresses or keys. */
static void ac10u_radio_sample(struct rtl8192cd_priv *priv)
{
\tif (!(priv->drv_state & DRV_STATE_OPEN) || !IS_ROOT_INTERFACE(priv) ||
\t    !(OPMODE & WIFI_AP_STATE) ||
\t    !(priv->up_time == 5 || priv->up_time == 30 || priv->up_time == 120))
\t\treturn;
\tpr_info("AC10U 2G t=%lu ch=%u afe5=%08x rf18=%05x bcn_ok=%lu bcn_err=%lu rx=%lu crc=%lu\\n",
\t\t(unsigned long)priv->up_time,
\t\t(unsigned int)priv->pmib->dot11RFEntry.dot11channel,
\t\t(unsigned int)RTL_R32(0x94),
\t\t(unsigned int)phy_query_rf_reg(priv, RF_PATH_A, 0x18, bMask20Bits, 1),
\t\t(unsigned long)priv->ext_stats.beacon_ok,
\t\t(unsigned long)priv->ext_stats.beacon_er,
\t\t(unsigned long)priv->net_stats.rx_packets,
\t\t(unsigned long)priv->net_stats.rx_crc_errors);
}

void rtl8192cd_1sec_timer(unsigned long task_priv)
{
\tstruct rtl8192cd_priv *priv = (struct rtl8192cd_priv *)task_priv;

\tac10u_radio_sample(priv);
"""),
])
print("Integrated 8197F: crystal and package now read from the SoC")

# Transmit power. The vendor callback subtracts from the calibration tables in
# place: "automatic" arrives as 0 dBm and lowers them by about 20 dB, and a later
# fixed value adds the difference to the already clipped entries. Keep the tables
# untouched and cap every rate at the lower of country limit and user setting.
def between(data, start, end):
    assert data.count(start) == 1 and data.count(end) == 1, (start, end)
    return data[data.index(start):data.index(end)]

cfg = (ref / rtl / "src/8192cd_cfg80211.c").read_bytes()
# A client that returns with a cached key (PMKID) never got an answer: the driver waits for one
# from hostapd, which does not send it through nl80211. The first call of hostapd for this client
# tells its decision: it sets the station up, or it removes it because the key is not known any more.
# Status 53 (invalid PMKID) makes the client log in again at once, for example after a restart.
answer = b"""\tif (pstat->has_pmkid) {
\t\tpstat->has_pmkid = 0;
\t\tissue_asocrsp(priv, %s, pstat,
\t\t\t      pstat->assoc_type == WIFI_ASSOCREQ ? WIFI_ASSOCRSP : WIFI_REASSOCRSP, 0);
\t}
"""
patch_driver("src/8192cd_cfg80211.c", [
(b"\tpstat->in_cfg80211_del_station = 1;\n\n\t// If station fallbacks", answer % b"53" + b"\tpstat->in_cfg80211_del_station = 1;\n\n\t// If station fallbacks"),
(b"\tif(pstat == NULL)\n\t\tgoto realtek_cfg80211_change_station_end;\n", b"\tif(pstat == NULL)\n\t\tgoto realtek_cfg80211_change_station_end;\n" + answer % b"_STATS_SUCCESSFUL_"),
(b"""_RSNX_IE_, &len, beacon->tail_len);
\t\tif(p) {""", b"""_RSNX_IE_, &len, beacon->tail_len);
\t\tif (p && len + 2 <= sizeof(priv->rsn_xe)) {"""),
# The driver counted scans to guess whether hostapd wanted automatic channel
# selection. The neighbour scan before 40 MHz operation looked the same, so the
# configured channel was replaced. hostapd has already chosen the channel here,
# also in automatic mode, where it uses the survey data of this driver.
(b"\t\tif (priv->pmib->dot11OperationEntry.use_driver_acs) {\n\t\t\tif (priv->pmib->dot11nConfigEntry.dot11nCoexist) {\n",
 b"\t\tpr_info(\"AC10U: 2.4 GHz AP on channel %d, width %d\\n\",\n"
 b"\t\t\tieee80211_frequency_to_channel(info->chandef.chan->center_freq), info->chandef.width);\n"
 b"\t\tif (0) {\t/* use_driver_acs */\n\t\t\tif (priv->pmib->dot11nConfigEntry.dot11nCoexist) {\n"),
(between(cfg, b"unsigned int get_max_power(struct rtl8192cd_priv *priv)\n", b"struct rtl8192cd_priv* get_priv_from_wdev(struct rtknl *rtk, struct wireless_dev *wdev)\n{"),
b"""/* Limit in dBm for both chains together. */
int ac10u_2g_dbm(struct rtl8192cd_priv *priv, unsigned int channel)
{
\tstruct ieee80211_channel *c;
\tint dbm;

\tif (!priv->rtk || !priv->rtk->wiphy)
\t\treturn 0;
\tc = ieee80211_get_channel(priv->rtk->wiphy,
\t\tieee80211_channel_to_frequency(channel, NL80211_BAND_2GHZ));
\tif (!c || (c->flags & IEEE80211_CHAN_DISABLED))
\t\treturn 0;
\tdbm = clamp(c->max_power, 0, 30);
\tif (priv->rtk->pwr_set_dbm > 0)
\t\tdbm = min(dbm, priv->rtk->pwr_set_dbm);
\treturn dbm;
}

static int realtek_cfg80211_set_tx_power(struct wiphy *wiphy,
\t\t\t\t  struct wireless_dev *wdev,
\t\t\t\t  int radio_idx,
\t\t\t\t  enum nl80211_tx_power_setting type, int mbm)
{
\tstruct rtknl *rtk = wiphy_priv(wiphy);
\tstruct rtl8192cd_priv *priv = realtek_get_priv(wiphy, NULL);

\t/* 0 means the country limit. */
\trtk->pwr_set_dbm = type == NL80211_TX_POWER_AUTOMATIC ? 0 : max(MBM_TO_DBM(mbm), 1);

\tif ((OPMODE & WIFI_AP_STATE) && priv->pmib->dot11RFEntry.dot11channel)
\t\tSwChnl(priv, priv->pmib->dot11RFEntry.dot11channel, priv->pmib->dot11nConfigEntry.dot11n2ndChOffset);
\treturn 0;
}

"""),
(b"""\tif(rtk->pwr_set_dbm)
\t\t*dbm = rtk->pwr_set_dbm;
\telse
\t*dbm = 13;
""", b"""\t*dbm = priv ? ac10u_2g_dbm(priv, priv->pmib->dot11RFEntry.dot11channel) : 0;
"""),
])

hal = (ref / rtl / "src/WlanHAL/RTL88XX/Hal88XXPhyCfg.c").read_bytes()
ofdm = hal[hal.index(b"\nPHYSetOFDMTxPower88XX_N("):hal.index(b"\nPHYSetCCKTxPower88XX_N(")]
cck = hal[hal.index(b"\nPHYSetCCKTxPower88XX_N("):hal.index(b"\nconvert_diff_819X_N(")]
def capped(body, names):
    import re
    count = 0
    for name, cap in names:
        body, n = re.subn(rb"\b(" + name + rb"\([0-9]+\))", rb"AC10U_CAP(\1, " + cap + rb")", body)
        count += n
    return body, count
new_ofdm, n = capped(ofdm, ((b"HAL_VAR_OFDMTxAgcOffset_[AB]", b"cap_ofdm"), (b"HAL_VAR_MCSTxAgcOffset_[AB]", b"cap_ht")))
assert n == 48, n
new_cck, n = capped(cck, ((b"HAL_CCKTxAgc_[AB]", b"cap_cck"),))
assert n == 8, n
first = b"\tPRTL8192CD_PRIV\t\tpriv = Adapter;\n"
assert new_ofdm.count(first) == 1
new_ofdm = new_ofdm.replace(first, first + b"""\tint cap_ofdm = ac10u_2g_cap(Adapter, channel, Adapter->pshare->tgpwr_OFDM_new[RF_PATH_A]);
\tint cap_ht = ac10u_2g_cap(Adapter, channel, Adapter->pshare->tgpwr_HT1S_new[RF_PATH_A]);
""")
last = b"\treturn RT_STATUS_SUCCESS;\n}"
pos = new_ofdm.rindex(last)
new_ofdm = new_ofdm[:pos] + b"""\tpr_info_ratelimited("AC10U: 2.4 GHz ch %u limit %d dBm, rate caps %d/%d, base %u/%u, target %d/%d\\n",
\t\tchannel, ac10u_2g_dbm(Adapter, channel), cap_ofdm, cap_ht, pwrlevelHT40_1S_A, pwrlevelHT40_1S_B,
\t\tAdapter->pshare->tgpwr_OFDM_new[RF_PATH_A], Adapter->pshare->tgpwr_HT1S_new[RF_PATH_A]);
""" + new_ofdm[pos:]
first = b"\tunsigned int writeVal = 0;\n"
pos = new_cck.index(first) + len(first)
new_cck = new_cck[:pos] + b"\tint cap_cck = ac10u_2g_cap(Adapter, channel, Adapter->pshare->tgpwr_CCK_new[RF_PATH_A]);\n" + new_cck[pos:]
head = b"enum rt_status" if hal[:hal.index(ofdm)].endswith(b"enum rt_status") else None
assert head, hal[hal.index(ofdm)-40:hal.index(ofdm)]
helper = b"""extern int ac10u_2g_dbm(struct rtl8192cd_priv *priv, unsigned int channel);

/* Half dB steps relative to the calibrated target, for one of two chains. */
static int ac10u_2g_cap(struct rtl8192cd_priv *priv, unsigned int channel, int target)
{
\treturn 2 * ac10u_2g_dbm(priv, channel) - 6 - target;
}
#define AC10U_CAP(offset, cap) min_t(int, (s1Byte)(offset), (cap))

enum rt_status"""
patch_driver("src/WlanHAL/RTL88XX/Hal88XXPhyCfg.c", [(head + ofdm, helper + new_ofdm), (cck, new_cck)])
print("Integrated 8197F: power follows the country limit and the user setting")
patches = ("900-rtw88-8822b-add-rtl8197f-calibration.patch", "902-rtw88-8822b-ac10u-regulatory-power.patch", "903-rtw88-8822b-pcie-batching.patch", "904-rtw88-pci-wait-for-rx-tag.patch", "905-rtw88-8822b-ap-beamforming.patch", "906-rtw88-limit-queue-memory-and-irq-priority.patch",
           "907-rtw88-8822b-beamforming-two-antennas.patch", "908-rtw88-pci-multicast-must-not-stop-traffic.patch")
# An experiment patch from an earlier build must not get into the image.
for stale in Path("package/kernel/mac80211/patches/rtl").glob("999-*.patch"):
    stale.unlink()
for name in patches:
    patch = Path("package/kernel/mac80211/patches/rtl") / name
    data = (source / patch).read_bytes()
    if not patch.exists() or patch.read_bytes() != data:
        patch.write_bytes(data)
print("PCIe 8822BE selected: RFE6, channels and power from the regulatory domain")
# Settings of the earlier RAM lab image must not leak into the flash image.
for stale in ("etc/config/network", "etc/uci-defaults/95_ac10u_lab", "usr/bin/ac10u-check"):
    (Path("files") / stale).unlink(missing_ok=True)
for name in (source / "files").rglob("*"):
    if name.is_file():
        dest = name.relative_to(source)
        dest.parent.mkdir(exist_ok=True, parents=True)
        shutil.copyfile(name,dest)
        dest.chmod(0o755 if name.read_bytes().startswith(b"#!") else 0o644)
