#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline tests. No serial device, real dump or network connection required."""
from pathlib import Path
from unittest.mock import patch
import binascii
import hashlib
import json
import struct
import tempfile
import unittest
import boot
import calibration
import pack

MAC=b'\x02\x10\x20\x30\x40\x50'

def fake_sector():
    data={'HW_NIC0_ADDR':MAC.hex(),'test_secret':'do_not_forward'}
    for r in (0,1):
        base=f'HW_WLAN{r}_'
        data[base+'WLAN_ADDR']=f'02abcdef000{r}'
        data[base+'11N_XCAP']=str(40+r)
        data[base+'11N_THER']=str(20+r)
    for name in ('CCK_A','CCK_B','HT40_1S_A','HT40_1S_B','DIFF_HT40_2S','DIFF_HT20','DIFF_OFDM'):
        data['HW_WLAN1_TX_POWER_'+name]='18'*14
    for path in ('A','B'):
        data['HW_WLAN0_TX_POWER_5G_HT40_1S_'+path]='20'*196
        data['HW_WLAN0_TX_POWER_DIFF_5G_20BW1S_OFDM1T_'+path]='e2'*14
        data['HW_WLAN0_TX_POWER_DIFF_5G_40BW2S_20BW2S_'+path]='f0'*14
    values=''.join(f'{k}={v}\n' for k,v in data.items()).encode().ljust(65528,b'\0')
    return (struct.pack('<II',binascii.crc32(values),1)+values)[:4096]


class Tests(unittest.TestCase):
    def test_sector(self):
        data=fake_sector()
        nic,cells=calibration.decode(data,MAC)
        self.assertEqual(len(cells),3200)
        self.assertEqual((nic,cells[149],cells[1752]),(MAC,40,21))
        self.assertEqual(cells[1474:1488],b'\xe2'*14)
        self.assertEqual(cells[1648:1662],b'\x18'*14)
        self.assertNotIn(b'do_not_forward',cells)
        with self.assertRaises(ValueError):
            calibration.decode(data,b'\x02'*6)
        with self.assertRaises(ValueError):
            calibration.decode(data[:-1]+b'\x01',MAC)

    def test_unexpected_confirmation(self):
        class Port:
            in_waiting=0
            written=bytearray()
            def write(self,b):
                self.written.extend(b)
                return len(b)
            def read(self,n):
                return b'Wrong direction -->'
        port=Port()
        with patch('time.sleep'):
            with self.assertRaisesRegex(ValueError,'prompt'):
                calibration.read_live(port,lambda a,n:calibration.FLR_SIGNATURES[a],lambda s:None,MAC)
        self.assertEqual(port.written,calibration.READ_CMD.encode()+b'\r')

    def test_image(self):
        with tempfile.TemporaryDirectory() as work,patch.object(boot,'FOLDER',Path(work)):
            payload=bytes(0xA00000+64)
            data=pack.loader(len(payload),0x80A00000,binascii.crc32(payload))+payload
            info=dict(os='OpenWrt RAM rehearsal',kernel='6.18.36',sha256=hashlib.sha256(data).hexdigest(),
                      bytes=len(data),loader_address='A1800000',loader_bytes=2048,kernel_entry='80A00000')
            (boot.FOLDER/'manifest.json').write_text(json.dumps(info))
            (boot.FOLDER/'ac10u-openwrt.ram').write_bytes(data)
            self.assertEqual(boot.read_image(b'x',b'y'),data)
            (boot.FOLDER/'ac10u-openwrt.ram').write_bytes(data[:-1]+b'\1')
            with self.assertRaisesRegex(RuntimeError,'hash'):
                boot.read_image()

    def test_header(self):
        for n in (2,3,4096,65535):
            image=pack.cs6c.wrap(bytes((i*7+n)&255 for i in range(n)))
            # Padded so that the next file part is off the 16 byte grid of the boot code.
            self.assertEqual((len(image)%16,len(pack.cs6c.check(image+b'tail'))),(8,n+(6-n)%16))
            bad=bytearray(image); bad[17]^=1
            with self.assertRaisesRegex(ValueError,'checksum'):
                pack.cs6c.check(bytes(bad))

    def test_tftp(self):
        class UDP:
            def __init__(self):
                self.received=bytearray()
                self.seq=0
            def sendto(self,data,peer):
                if self.seq==0:
                    assert peer==(boot.ROUTER,69) and data.startswith(b'\0\x02ac10u-ram.bin\0')
                else:
                    assert peer==(boot.ROUTER,2099)
                    assert data[:4]==struct.pack('!HH',3,self.seq)
                    self.received.extend(data[4:])
                self.seq+=1
            def recvfrom(self,n):
                if self.seq==1:
                    raise TimeoutError
                return struct.pack('!HH',4,self.seq-1),(boot.ROUTER,2099)
            def getsockname(self):
                return boot.PC,40000
            def settimeout(self,dt):
                pass
        for size in (512,513,4096):
            udp=UDP()
            payload=b'a'*size
            boot.upload(udp,lambda s:None,lambda n,p:2099 if (n,p)==(0,40000) else 0,payload,lambda:None)
            self.assertEqual(udp.received,payload)
            self.assertEqual(udp.seq,2+size//512)

if __name__=='__main__':
    unittest.main()
