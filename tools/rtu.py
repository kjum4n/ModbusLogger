"""Local read-only Modbus TCP bridge and receive-only serial monitor for MBR1."""
import argparse
import csv
from datetime import datetime, timezone
import socket
import struct
import time


def crc(data):
    value = 65535
    for byte in data:
        value ^= byte
        for _ in range(8):
            value = (value >> 1) ^ (0xa001 if value & 1 else 0)
    return value


def encode(pdu):
    return pdu + struct.pack('<H', crc(pdu))


def exact(sock, length):
    buf = bytearray()
    while len(buf) < length:
        chunk = sock.recv(length-len(buf))
        if not chunk:
            raise EOFError
        buf.extend(chunk)
    return bytes(buf)


def link(args):
    sock = socket.create_connection((args.host, 1502), timeout=4)
    try:
        sock.sendall(struct.pack('<4sI3s', b'MBR1', args.baud, args.format.encode('ascii')))
        if exact(sock, 2) != b'OK':
            raise ConnectionError('Проверьте режим трансмиттера и FTDI')
        return sock
    except BaseException:
        sock.close()
        raise


def request(sock, unit, pdu):
    fn = pdu[0]
    if fn not in range(1, 5):
        return bytes([fn | 128, 1])
    if len(pdu) != 5 or not 1 <= unit <= 247:
        return bytes([fn | 128, 3])
    address, count = struct.unpack('>HH', pdu[1:])
    if not 1 <= count <= (2000 if fn <= 2 else 125) or address+count > 65536:
        return bytes([fn | 128, 3])
    sock.sendall(encode(bytes([unit])+pdu))
    head = exact(sock, 3)
    expected = (count+7)//8 if fn <= 2 else count*2
    if head[0] != unit or not (head[1] == fn | 128 or head[1] == fn and head[2] == expected):
        raise ValueError('Неожиданный ответ')
    frame = head + exact(sock, 2 if head[1] & 128 else expected+2)
    if crc(frame):
        raise ValueError('CRC')
    return frame[1:-2]


def serve(args):
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', args.port))
        listener.listen(1)
        print('FC01–04 на 127.0.0.1', args.port)
        while True:
            client, _ = listener.accept()
            try:
                with client, link(args) as serial:
                    client.settimeout(60)
                    while True:
                        tx, proto, length, unit = struct.unpack('>HHHB', exact(client, 7))
                        if proto or not 2 <= length <= 254:
                            break
                        pdu = exact(client, length-1)
                        broken = False
                        try:
                            answer = request(serial, unit, pdu)
                        except (OSError, EOFError, ValueError):
                            answer = bytes([pdu[0] | 128, 11])
                            broken = True
                        client.sendall(struct.pack('>HHHB', tx, 0, 1+len(answer), unit)+answer)
                        if broken:
                            break
            except (OSError, EOFError) as exc:
                print('Сеанс завершён', exc)


def frames(buf):
    # USB packet boundaries do not represent RTU frame boundaries.
    # Keep a partial prefix until a later complete CRC-valid candidate appears.
    while len(buf) >= 5:
        found = False
        for start in range(len(buf)-4):
            unit, fn, n = buf[start:start+3]
            if unit > 247:
                continue
            if 1 <= fn <= 4:
                sizes = [8, 5+n]
            elif fn in (5, 6):
                sizes = [8]
            elif fn in (15, 16) and len(buf)-start >= 7:
                sizes = [8, 9+buf[start+6]]
            elif fn & 128:
                sizes = [5]
            else:
                continue
            for length in sizes:
                if length <= 256 and start+length <= len(buf):
                    frame = bytes(buf[start:start+length])
                    if not crc(frame):
                        del buf[:start+length]
                        yield frame
                        found = True
                        break
            if found:
                break
        if not found:
            del buf[:-255]
            return


def listen(args):
    with link(args) as serial, open(args.file, 'x', newline='', encoding='utf-8-sig') as out:
        serial.settimeout(None)
        rows = csv.writer(out, delimiter=';')
        rows.writerow(['UTC','slave','fc','hex'])
        buf = bytearray()
        while True:
            chunk = serial.recv(512)
            if not chunk:
                return
            buf.extend(chunk)
            for frame in frames(buf):
                record = [datetime.now(timezone.utc).isoformat(timespec='milliseconds'),
                          frame[0],frame[1],frame.hex(' ')]
                print(*record)
                rows.writerow(record)
                out.flush()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=['listen','gateway'])
    parser.add_argument('--host', default='192.168.4.1')
    parser.add_argument('--baud', type=int, default=9600)
    parser.add_argument('--format', choices=['8N2','8N1','8E1','8O1'], default='8N2')
    parser.add_argument('--port', type=int, default=1503)
    parser.add_argument('--file', default=time.strftime('rtu_%Y%m%d_%H%M%S.csv'))
    opt = parser.parse_args()
    (listen if opt.mode == 'listen' else serve)(opt)
