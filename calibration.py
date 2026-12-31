"""Tenda AC10U V1.1 factory radio data. Never log the raw key/value sector."""
# SPDX-License-Identifier: GPL-2.0-only
import re
import struct
import time
import zlib

SCRATCH = 0xA3000000
READ_CMD = "FLR A3000000 20000 1000"
FLR_SIGNATURES = {
    0x80018F10: (0x80016F94,3,0x8001164C,0x80016F98),
    0x8001164C: (0x27BDFFD8,0xAFBF0024,0xAFB20020,0xAFB1001C),
    0x800116DC: (0x02202021,0x02402821,0x0C002250,0x02003021),
}
CAL_SIZE = 1600
MARKER = (b"AC10U:INSERT-LIVE-RADIO-CELLS:v1\x00").ljust(CAL_SIZE*2, b"\xa5")


def check(value, message):
    if not value:
        raise ValueError(message)


def decode(sector, board_mac=None):
    """Decode exactly the whitelisted values. WLAN0=5 GHz, WLAN1=2.4 GHz."""
    check(8 < len(sector) <= 65536, "Factory data length")
    crc, = struct.unpack_from("<I", sector)
    data = sector[8:].ljust(65536-8,b"\x00")
    check(zlib.crc32(data) == crc, "Factory CRC mismatch, refusing guessed data")
    entries = data.split(b"\x00",1)[0].splitlines()
    values = {}
    for row in entries:
        key, sep, value = row.partition(b"=")
        if not sep or not re.fullmatch(rb"HW_(NIC0_ADDR|WLAN[01]_(WLAN_ADDR|11N_(XCAP|THER)|TX_POWER_[A-Z0-9_]+))",key):
            continue
        name = key.decode('ascii')
        check(name not in values, "Duplicate factory field " + name)
        values[name] = value.strip()

    def hextable(key, count):
        v = values.get(key,b"")
        check(len(v)==count*2 and re.fullmatch(rb"[A-Fa-f0-9]+",v),
              "Invalid or missing table " + key)
        return bytes.fromhex(v.decode("ascii"))

    def number(key, high):
        v = values.get(key,b"")
        check(re.fullmatch(rb"[0-9]{1,3}",v) and 0<int(v)<=high,
              "Invalid factory scalar " + key)
        return int(v)

    def address(key):
        value=hextable(key,6)
        check(not value[0]&1 and any(value), "Invalid address in "+key)
        return value

    nic=address("HW_NIC0_ADDR")
    if board_mac is not None:
        check(nic == board_mac,"Factory NIC0 differs from boot banner")
    b5, b2 = bytearray(CAL_SIZE), bytearray(CAL_SIZE)
    for prefix, buf in (("HW_WLAN0_",b5),("HW_WLAN1_",b2)):
        buf[0:6] = address(prefix+"WLAN_ADDR")
        buf[149] = number(prefix+"11N_XCAP",62)
        buf[152] = number(prefix+"11N_THER",254)
    for i, key in enumerate(("CCK_A","CCK_B","HT40_1S_A","HT40_1S_B",
                              "DIFF_HT40_2S","DIFF_HT20","DIFF_OFDM")):
        t = hextable("HW_WLAN1_TX_POWER_"+key,14)
        if i<4:
            check(min(t)>0 and max(t)<=63,"Invalid 2.4 GHz power index")
        b2[48+14*i:62+14*i] = t
    for path, base, ht1, ht2 in (("A",163,1250,1264),("B",359,1474,1488)):
        t=hextable("HW_WLAN0_TX_POWER_5G_HT40_1S_"+path,196)
        check(all(0<t[n-1]<=63 for n in (36,44,52,60,100,108,116,124,132,140,149,157,165,173)),
              "Invalid 5 GHz power index")
        b5[base:base+196] = t
        for off, name in ((ht1,"20BW1S_OFDM1T_"),(ht2,"40BW2S_20BW2S_")):
            b5[off:off+14] = hextable("HW_WLAN0_TX_POWER_DIFF_5G_"+name+path,14)
    # Tenda has no separate VHT offsets in this format. Leave absent ones at
    # zero, keep APs disabled and restrict testing to HT20 until characterised.
    return nic,bytes(b5+b2)


def read_live(port, words, log, board_mac=None):
    """Only accept this board's read-only FLR confirmation and destination."""
    for offset, expected in FLR_SIGNATURES.items():
        check(words(offset,4) == expected, "Flash read command signature mismatch")
    check(not port.in_waiting,"Unexpected UART traffic before factory read")
    log("Reading radio tables from SPI offset 0x20000 to temporary RAM")
    def send(line):
        for c in line.encode("ascii")+b"\r":
            check(port.write(bytes([c]))==1,"Serial write failed")
            time.sleep(.006)
    def until(end):
        packet=bytearray()
        deadline=time.monotonic()+5
        while len(packet)<4096 and time.monotonic()<deadline:
            packet.extend(port.read(max(1,min(512,port.in_waiting))))
            if packet.rstrip().endswith(end):
                break
        return bytes(packet).strip()
    send(READ_CMD)
    query=until(b"-->")
    pattern=(rb"FLR A3000000 20000 1000\s+Flash read from (?:0x)?0*20000 to "
             rb"(?:0x)?A3000000 with (?:0x)?0*1000 bytes \?\s+\(Y\)es , \(N\)o \? -->")
    if not re.fullmatch(pattern,query,re.I):
        if b"Flash read from " in query and len(query)<220:
            log("Read confirmation differed: "+repr(query))
        raise ValueError("Read prompt not recognized. No confirmation sent.")
    send("Y")
    result=until(b"<RealTek>")
    check(b"Flash Read Successed!" in result and result.endswith(b"<RealTek>"),
          "No flash read confirmation")
    part=bytearray()
    for n in range(0,4096,128):
        part.extend(struct.pack("<32I",*words(SCRATCH+n,32)))
    nic, cells=decode(part,board_mac)
    log("Factory CRC OK, NIC0 suffix="+nic.hex(":")[-5:].upper())
    for label,off in (("5GHz",0),("2.4GHz",1600)):
        log(f"{label}: XCAP={cells[off+149]} THER={cells[off+152]} A/B tables validated")
    return nic,cells
