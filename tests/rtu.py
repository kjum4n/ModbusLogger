import sys
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'tools'))
from rtu import frames,encode,request
class Serial:
    def __init__(self, reply):
        self.reply=reply
        self.sent=[]
    def sendall(self,b):
        self.sent.append(b)
    def recv(self,n):
        result=self.reply[:1]
        self.reply=self.reply[1:]
        return result
for f in range(1,5):
    pdu=bytes([f,112,0,0,1])
    answer=bytes([f,1,1]) if f<3 else bytes([f,2,0,10])
    good=encode(b'\1'+answer)
    sock=Serial(good)
    assert request(sock,1,pdu)==answer
    raw=encode(b'\1'+pdu)
    assert sock.sent==[raw]
    data=bytearray()
    seen=[]
    for b in b'noise'+raw+good:
        data.append(b)
        seen.extend(frames(data))
    assert seen==[raw,good]
    assert request(Serial(encode(bytes([1,f|128,2]))),1,pdu)==bytes([f|128,2])
    try:request(Serial(good[:-1]+bytes([good[-1]^1])),1,pdu)
    except ValueError:pass
    else:raise AssertionError()
for f in (5,6,15,16):
    sock=Serial(b'')
    assert request(sock,1,bytes([f,0,0,0,1]))==bytes([f|128,1])
    assert not sock.sent
print('PASS: passive parser, fragmented replies, exception, bad CRC and write refusal')
