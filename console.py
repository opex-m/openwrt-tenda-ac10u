"""Watch procd on the AC10U serial console, run the local diagnostic only."""
# SPDX-License-Identifier: GPL-2.0-only
import re
import os
import subprocess
import time

def check_openwrt(port, log):
    raw, line = bytearray(),bytearray()
    deadline=time.monotonic()+180
    enter=False
    sent=False
    while time.monotonic()<deadline and len(raw)<512*1024:
        buf=port.read(max(1,min(4096,port.in_waiting)))
        if not buf:
            continue
        raw.extend(buf)
        line.extend(buf)
        while b"\n" in line:
            ln,_,line=line.partition(b"\n")
            log(ln.rstrip(b"\r").decode("ascii","backslashreplace"))
        if any(s in raw for s in (b"CRC ERROR",b"Kernel panic",b"Oops[#",b"Out of memory: Killed process")):
            time.sleep(1)
            log(port.read(port.in_waiting).decode("ascii","backslashreplace"))
            raise RuntimeError("Boot error; retain the UART log")
        if not enter and b"Linux version 6.18.36" in raw and b"Tenda AC10U" in raw and \
                b"Please press Enter to activate this console" in raw:
            port.write(b"\r")
            enter=True
        if not sent and enter and b"OpenWrt" in raw and re.search(rb"root@[^:\r\n]+:[^\r\n]*# ",raw):
            time.sleep(2)
            for c in b"echo OW-$((78+4))\r":
                port.write(bytes([c]))
                time.sleep(.014)
            sent=True
        if sent and b"OW-82" in raw:
            log("OpenWrt shell: PASS")
            # The LAN port comes up some seconds after the console.
            quick=["ping.exe","-4","-n","1","-w","1000"] if os.name=="nt" else ["ping","-c","1","-W","1"]
            for _ in range(40):
                try:
                    if b"TTL=" in subprocess.run(quick+["192.168.77.1"],timeout=10,capture_output=True).stdout.upper():
                        break
                except (OSError,subprocess.TimeoutExpired):
                    pass
                time.sleep(1)
            for size in (32,1472):
                try:
                    ping=["ping.exe","-4","-n","3","-l",str(size),"-f","-w","1200"] if os.name=="nt" else \
                         ["ping","-c","3","-s",str(size),"-M","do","-W","2"]
                    out=subprocess.run(ping+["192.168.77.1"],timeout=10,capture_output=True)
                    count=sum(1 for ln in out.stdout.splitlines()
                              if b"192.168.77.1" in ln and b"TTL=" in ln.upper())
                    log(f"PC -> LAN IPv4 DF {size} bytes: {count}/3")
                except (OSError,subprocess.TimeoutExpired) as ex:
                    log("Ping unavailable: "+str(ex))
            log("Boot finished. Releasing the serial port.")
            return
    if line:
        log(repr(bytes(line[:250])))
    raise RuntimeError("OpenWrt test timeout. Check the UART log.")
