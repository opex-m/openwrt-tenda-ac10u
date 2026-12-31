"""AC10U V1.1 OpenWrt boot from RAM via UART and direct LAN."""
import calibration
import binascii
from pack import loader, HEADER
import hashlib
import json
import os
from datetime import datetime
from pathlib import Path
import re
import socket
import struct
from console import check_openwrt
import sys
import time

PC, ROUTER = "192.168.77.2", "192.168.77.1"
BASE = 0xA1800000
PROMPT = b"<RealTek>"
NAME = b"ac10u-ram.bin"
FOLDER = Path(__file__).resolve().parent / "out"
# Read-only signatures of the boot date, console, jump and auto-burn check.
SIGNATURES = {
    0x80016234: (0x37313032, 0x2E37302E, 0x302D3732, 0x31313A39),
    0x8000BA38: (0x90A30000, 0x30630020, 0x1060FFF5, 0x308300FF),
    0x80011B94: (0x0200C821, 0x0320F809, 0, 0x00001021),
    0x800025F8: (0x8C4272EC, 0x10400008, 0x8FBF002C, 0x3C028001),
}


def require(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def pick_port(name=None):
    """--port, else the variable AC10U_PORT, else the only USB serial adapter."""
    name = name or os.environ.get("AC10U_PORT")
    if name:
        return name
    from serial.tools.list_ports import comports
    found = [p.device for p in comports() if p.vid is not None]
    require(len(found) == 1, "Choose the serial port with --port. USB adapters found: "+(", ".join(found) or "none"))
    return found[0]


def open_port(name=None):
    import serial
    port = serial.Serial(port=None, baudrate=115200, timeout=.08, write_timeout=.6)
    port.port = pick_port(name)
    port.dtr = port.rts = False
    return port


def read_image(nic=None,cells=None):
    """The image needs no patching: it reads its factory data from the flash."""
    meta=json.loads((FOLDER/"manifest.json").read_text(encoding="ascii"))
    image=(FOLDER/"ac10u-openwrt.ram").read_bytes()
    require(meta["os"]=="OpenWrt RAM rehearsal" and meta["kernel"]=="6.18.36","Wrong build")
    require(HEADER < len(image)==meta["bytes"]<0x1800000 and
            hashlib.sha256(image).hexdigest()==meta["sha256"],"Image size or hash mismatch")
    require(meta["loader_address"]==f"{BASE:08X}" and meta["loader_bytes"]==HEADER and
            meta["kernel_entry"]=="80A00000","Unexpected staging layout")
    payload=image[HEADER:]
    require(loader(len(payload),0x80A00000,binascii.crc32(payload))==image[:HEADER],"Wrong loader")
    return image


def interrupt_boot(port, log):
    log("READY - power-cycle the router now. Keep the USB adapter connected.")
    deadline = time.monotonic()+120
    trace = bytearray()
    sent = 0
    last = 0
    while time.monotonic() < deadline:
        trace.extend(port.read(max(1, min(512,port.in_waiting))))
        if len(trace) > 16384:
            del trace[:-8192]
        if b"RTL8197F boot code at 2017.07.27-09:11+0800 v3.4.11B.9" not in trace:
            continue
        if PROMPT in trace:
            require(b"DRAM Size: 64MB" in trace, "Wrong DRAM size")
            log("RealTek monitor entered. Waiting for Ethernet link.")
            time.sleep(3)
            m = re.search(rb"Mac addr:\s*((?:[a-fA-F0-9]{2}-){5}[a-fA-F0-9]{2})", trace)
            require(m and b"found w25q64" in trace,"Wrong flash or missing boot MAC")
            return bytes.fromhex(m[1].decode().replace("-",""))
        require(b"Jump to image start=" not in trace, "Missed Esc. Repeat a cold boot.")
        if b"wait for upgrage" in trace and b"Escape booting" not in trace:
            now = time.monotonic()
            if now-last > 0.18 and sent < 15:
                port.write(b"\x1b")
                sent += 1
                last=now
    raise RuntimeError("No matching bootloader in 120 s. Check the USB cable and power.")


def ask_help(port, cmd, log, attempts=4):
    """Monitor help. Esc bytes left from interrupting the boot spoil the first
    line, and their late answers can end the next one early. So wait for silence
    and ask again. Only this harmless request is ever repeated.
    """
    text = b""
    for attempt in range(attempts):
        end = time.monotonic()+5
        quiet = time.monotonic()+.4
        while time.monotonic() < min(end, quiet):
            if port.in_waiting:
                port.read(port.in_waiting)
                quiet = time.monotonic()+.4
        try:
            text = cmd("?")
        except RuntimeError as err:
            log(str(err))
            continue
        if b"COMMAND MODE HELP" in text and b"FLR: FLR" in text:
            return text
        log("No clean help text yet, asking again.")
    return text


def upload(udp, report, confirm_state, data, drain):
    """Binary TFTP with a fixed filename and the monitor's server TID."""
    peer = (ROUTER, 69)
    requests = [b"\0\2" + NAME + b"\0octet\0"]
    for i in range(0, len(data), 512):
        requests.append(struct.pack("!HH", 3, 1+i//512) + data[i:i+512])
    if len(data) % 512 == 0:
        requests.append(struct.pack("!HH",3,len(requests)))
    for number, packet in enumerate(requests):
        if number % 128 == 0:
            drain()
        # No repeat of the WRQ or the last block if the response was lost.
        # On this monitor a lost final ACK may coincide with a completed upload.
        udp.sendto(packet, peer)
        deadline = time.monotonic() + (2.5 if number == 0 else 1.5)
        while True:
            left = deadline - time.monotonic()
            try:
                if left <= 0:
                    raise socket.timeout()
                udp.settimeout(left)
                answer, src = udp.recvfrom(600)
            except socket.timeout:
                report(f"No UDP ACK {number}. Verifying the transfer on UART.")
                if number == len(requests)-1:
                    # Success text, size, address, flags and loader readback
                    # are required below, even with an ordinary final ACK.
                    return
                tid = confirm_state(number, udp.getsockname()[1])
                require(not number or peer[1] == tid, "Router TID changed")
                peer = (ROUTER, tid)
                break
            if src[0] != ROUTER or (number and src != peer):
                continue
            if answer.startswith(b"\0\5"):
                raise RuntimeError("TFTP error from bootloader")
            if answer == struct.pack("!HH", 4, number):
                peer = src
                if number<=1 or number%1024==0 or number==len(requests)-1:
                    report(f"ACK {number}/{len(requests)-1} from {src[0]}:{src[1]}")
                break


def run(port, udp, log, board_mac, probe=False):
    def receive(seconds):
        end = time.monotonic() + seconds
        buf = bytearray()
        while time.monotonic() < end and len(buf) < 65536:
            buf.extend(port.read(max(1, min(1024, port.in_waiting))))
            if buf.rstrip().endswith(PROMPT):
                break
        return bytes(buf).replace(b"\r", b"\n")

    def cmd(line, jumping=False):
        time.sleep(0.06)
        require(not port.in_waiting, "Unexpected console output before " + line)
        log("> " + line)
        for byte in line.encode("ascii") + b"\r":
            require(port.write(bytes([byte])) == 1, "Short UART write")
            time.sleep(0.004)
        if jumping:
            return
        out = receive(4)
        if not jumping:
            require(out.rstrip().endswith(PROMPT), "Missing <RealTek> after " + line)
            require(line.encode() in out, "UART echo differs after " + line)
            if b"Unknown command" in out:
                log("Monitor returned Unknown command for " + line)
                require(line == "?", "Unsupported monitor command")
            if line.startswith(("IPCONFIG", "LOADADDR", "AUTOBURN", "ETH")):
                log(repr(out[:180]))
        return out

    def read_words_once(addr, n):
        raw = cmd(f"DW {addr:08X} {n}")
        rows = re.findall(rb"(?im)^[ \t]*([0-9a-f]{8}):"
                          rb"((?:[ \t]+[0-9a-f]{8}){4})[ \t]*$", raw)
        # A noisy read can lose a UART line despite a complete prompt and echo.
        # Do not expose the raw text of a factory-sector read.
        if len(rows)*4 != n:
            log(f"Incomplete DW at {addr:08X}: {len(rows)} of {n//4} lines")
            return None
        result = []
        for j, (label, vals) in enumerate(rows):
            require(int(label, 16) == addr+j*16, "Wrong DW address")
            result.extend(int(word, 16) for word in vals.split())
        return tuple(result)

    def words(addr,n):
        result=read_words_once(addr,n)
        if result is not None:
            return result
        # Only repeat the read-only DW command after a complete monitor
        # prompt. Never retry flash commands, jumps or network transfers.
        parts=[]
        for off in range(0,n,8):
            count=min(n-off,8)
            for _ in range(3):
                time.sleep(.08)
                part=read_words_once(addr+4*off,count)
                if part is not None:
                    parts.extend(part)
                    break
            else:
                raise RuntimeError(f"Repeated UART read error at {addr+4*off:08X}")
        return tuple(parts)

    def guard():
        require(words(0x800172EC, 4)[0] == 0, "Auto-burn flag is not zero")
        require(words(0x80017228, 4)[0] == BASE, "TFTP address differs")
        flags = words(0x800191D0, 4)
        require(flags[0] == 0 and flags[1] == 1, "Unexpected jump or TFTP state")
        log("Auto-burn off, auto-jump off, TFTP enabled, RAM address confirmed.")

    help_text = ask_help(port, cmd, log)
    for marker in (b"COMMAND MODE HELP", b"AUTOBURN: 0/1", b"LOADADDR:",
                   b"IPCONFIG:", b"J: Jump to", b"DW <Address>", b"CP0"):
        require(marker in help_text, "Unexpected monitor help")
    for addr, signature in SIGNATURES.items():
        require(words(addr, 4) == signature, f"Boot code differs at {addr:08X}")
    log("Monitor signatures verified.")
    require(b"AutoBurning=0" in cmd("AUTOBURN 0"), "Missing AutoBurning=0")
    require(b"FLR: FLR" in help_text, "No FLR command")
    nic, cells = calibration.read_live(port, words, log, board_mac)
    tag_path = FOLDER.parent / "logs" / "board.tag"
    tag = hashlib.sha256(nic).hexdigest()
    if board_mac is not None:
        tag_path.write_text(tag,encoding="ascii")
    else:
        require(tag_path.is_file() and tag_path.read_text(encoding="ascii").strip()==tag,
                "Run a cold boot to verify the board identity before continuing")
    if probe:
        log("FACTORY READ OK. Leaving monitor idle. Radio records not saved.")
        return
    data = read_image(nic, cells)
    cpu = cmd("CP0")
    for item in re.findall(rb"CP0_\w+=0x[0-9a-fA-F]+", cpu):
        log(item.decode("ascii"))
    state = words(0x800191D0, 4)
    require(state[0] == 0, "Automatic execution pending. Power-cycle first.")
    if state[1] == 0:
        require(b"Ethernet init Okay" in cmd("ETH"), "Ethernet not initialized")
    cmd("IPCONFIG " + ROUTER)
    require(b"Target Address=192.168.77.1" in cmd("IPCONFIG"), "Router IP mismatch")
    cmd("LOADADDR A1800000")
    guard()
    transcript = bytearray()

    def transfer_state(number, local_port):
        # This monitor has a serial console on a separate cable. If an ACK
        # was lost, verify the active session and exact next block in RAM.
        # Don't infer acceptance from a timeout or guess a UDP port.
        transcript.extend(receive(0.3))
        require(b"TFTP Client Upload, File Name: " + NAME in transcript,
                "No UART confirmation of this filename")
        require(b"Success!" not in transcript, "Unexpected early completion")
        ctx = words(0x80019060, 12)
        tid, client = ctx[4] & 65535, ctx[4] >> 16
        next_block = ctx[1] & 65535
        log(f"UART TFTP state {ctx[5]}, router port {tid}, client port {client}, "
            f"next block {next_block}, received {ctx[8]} bytes")
        require(client == local_port and 2098 <= tid <= 2114, "Wrong TFTP ports")
        require(ctx[5] == 2 and next_block == number+1, "Wrong TFTP state")
        require(ctx[0] == BASE+512*number and ctx[8] == 512*number, "Wrong TFTP offset")
        guard()
        return tid

    def drain():
        waiting=port.in_waiting
        if waiting:
            transcript.extend(port.read(waiting))

    log(f"Sending ac10u-ram.bin ({len(data)} bytes) from {PC}:{udp.getsockname()[1]}.")
    try:
        upload(udp, log, transfer_state, data, drain)
    finally:
        status = bytes(transcript) + receive(3)
        for line in status.splitlines():
            if b"TFTP" in line or b"Success!" in line or b"Jump to" in line:
                log(repr(line[-128:]))
    require(status.rstrip().endswith(PROMPT), "No <RealTek> after TFTP")
    require(b"Success!" in status and NAME in status, "Missing upload confirmation")
    if b"File Size" in status:
        match = re.search(rb"(?i)File Size\s*=\s*([0-9a-f]+)\s+Bytes at\s+(?:0x)?A1800000", status)
        require(match and int(match[1],16)==len(data), "Unexpected TFTP size or address")
    guard()
    done=words(0x80019060,12)
    log(f"RAM base {done[0]:08X}, state {done[5]}, completed size {done[6]}, count {done[8]}")
    require(done[0]==BASE and done[5]==0 and done[6]==done[8]==len(data),
            "No matching completed RAM transfer in the monitor")
    tail=(len(data)-128)&~15
    require(words(BASE+tail,32)==struct.unpack_from("<32I",data,tail), "Tail mismatch")
    for offset in range(0, 2048, 128):
        expected = struct.unpack_from("<32I",data,offset)
        require(words(BASE+offset,32)==expected, f"Loader mismatch at {offset:#x}")
    log("Verified 2048 loader bytes. On-board CRC will check kernel and DTB.")
    cmd("J A1800000", jumping=True)
    check_openwrt(port, log)


def main():
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    path = FOLDER.parent / "logs" / f"uart-{stamp}.log"
    path.parent.mkdir(exist_ok=True)
    with path.open("x", encoding="utf-8") as file:
        def log(line):
            print(line, flush=True)
            print(line, file=file, flush=True)
        try:
            log("AC10U V1.1 | RAM only | 192.168.77.2 -> 192.168.77.1")
            require(sys.argv[1:] in ([], ["--probe"], ["--ready"], ["--probe-ready"]),
                    "Unsupported mode")
            probe = "--probe" in sys.argv or "--probe-ready" in sys.argv
            if not probe:
                read_image()
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
                port = open_port()
                with port:
                    log(port.port+" open, 115200 8N1.")
                    if sys.argv[1:] in (["--ready"], ["--probe-ready"]):
                        board_mac = None  # verify against the previous cold boot
                    else:
                        board_mac = interrupt_boot(port,log)
                    if not probe:
                        udp.bind((PC,0))
                    run(port, udp, log, board_mac, probe)
        except Exception as err:
            log("STOP - " + str(err))
            return 1
        finally:
            print("Log:", path)
    return 0


if __name__ == "__main__":
    sys.exit(main())

