import time, sys, serial
from pathlib import Path
def capture(port, label):
    filename = Path(label + '_' + time.strftime('%Y%m%d_%H%M%S') + '.txt')
    print('Press RESET once now (without BOOT). Recording for 40 s:', filename, flush=True)
    with filename.open('xb') as out:
        end = time.monotonic() + 40
        while time.monotonic() < end:
            data = port.read(512)
            if data:
                out.write(data)
                out.flush()
                print(data.decode('utf8','replace'),end='',flush=True)
    print('\nLog saved:',filename.resolve())
if __name__=='__main__':
    with serial.Serial(sys.argv[1],115200,timeout=0.25) as port:
        capture(port,sys.argv[2])
