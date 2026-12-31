"""Model our MIPS32 loader's delay slots, bounds, CRC, jumps and UART."""
import binascii
import struct
from pack import loader, BASE, HEADER, KSEG0, KSEG1

U32 = 0xffffffff

def simulate(payload, bad=False):
    entry=KSEG0+64
    blob = bytearray(loader(len(payload),entry,binascii.crc32(payload))+payload)
    if bad:
        blob[-8] ^= 1
    memory=bytearray(len(payload))
    regs=[0x31c0782d]*32
    regs[0]=0
    pc=BASE
    target=None
    serial=bytearray()
    cache=[]
    ready=0
    nic={0xb8010000: 0xc0000420, 0xb8010028: 0xff}
    crc_error=False
    for _ in range(50000+len(blob)*24):
        if pc==entry:
            assert not bad and memory==payload
            assert regs[4:8] == [0]*4
            assert b'AC10U: starting Linux' in serial
            assert nic == {0xb8010000:0x420,0xb8010028:0}
            assert cache==[(op,KSEG0+i) for op,n in [(1,32768),(0,65536)] for i in range(0,n,32)]
            return
        assert BASE<=pc<BASE+768 and pc%4==0
        word=struct.unpack_from("<I",blob,pc-BASE)[0]
        op=word>>26
        rs,rt,rd=(word>>21)&31,(word>>16)&31,(word>>11)&31
        x,y=regs[rs],regs[rt]
        imm=word&65535
        si=imm if imm<32768 else imm-65536
        ea=(x+si)&U32
        dst=target if target is not None else pc+4
        target=None
        if op==0:
            f=word&63
            sh=(word>>6)&31
            if f==0: regs[rd]=y<<sh
            elif f==2: regs[rd]=y>>sh
            elif f==8: target=x
            elif f==15: pass
            elif f==33: regs[rd]=x+y
            elif f==36: regs[rd]=x&y
            elif f==38: regs[rd]=x^y
            else: raise ValueError(hex(word))
            regs[rd] &= U32
        elif op in (4,5):
            if (x==y)==(op==4):
                target=pc+4+si*4
                if target==pc:
                    assert bad and b'CRC ERROR' in serial and not any(memory) and not cache
                    return
        elif op==9: regs[rt]=ea
        elif op==12: regs[rt]=x&imm
        elif op==13: regs[rt]=x|imm
        elif op==15: regs[rt]=imm<<16
        elif op in (35,36):
            if ea==0xb8147014:
                ready+=1
                regs[rt]=0x20 if ready%3==0 else 0
            elif ea in nic: regs[rt]=nic[ea]
            else:
                assert BASE<=ea<BASE+len(blob)
                regs[rt]=blob[ea-BASE] if op==36 else struct.unpack_from('<I',blob,ea-BASE)[0]
        elif op==40:
            assert ea==0xb8147024 and ready%3==0
            serial.append(y&255)
        elif op==43:
            if ea in nic: nic[ea]=y
            else:
                assert ea>=KSEG1 and ea<KSEG1+len(memory)
                struct.pack_into('<I',memory,ea-KSEG1,y)
        elif op==47: cache.append((rt,ea))
        else: raise ValueError(hex(word))
        regs[0]=0
        pc=dst
    raise RuntimeError("Loader failed to finish")


if __name__=="__main__":
    for size in (512, 1028, 16384):
        data=bytes((i*31+7)&255 for i in range(size))
        simulate(data)
        simulate(data, True)
    print("Loader model passed: 3 transfers, 3 single-bit errors rejected")
