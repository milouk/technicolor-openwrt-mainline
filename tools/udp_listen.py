# Listen on several UDP ports (udplog 6667, netconsole 6666) and log every
# datagram with a receive timestamp. Usage: python3 udp_listen.py LOGFILE [ports...]
import socket, select, sys, time
log = open(sys.argv[1], "a", buffering=1)
ports = [int(p) for p in sys.argv[2:]] or [6666, 6667]
socks = []
for p in ports:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try: s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    except Exception: pass
    s.bind(("0.0.0.0", p)); socks.append(s)
log.write(f"==== listener up {time.strftime('%H:%M:%S')} ports {ports} ====\n")
while True:
    r, _, _ = select.select(socks, [], [])
    for s in r:
        data, addr = s.recvfrom(65535)
        t = time.strftime('%H:%M:%S') + f".{int(time.time()*1000)%1000:03d}"
        for ln in data.decode("latin-1", "replace").splitlines():
            log.write(f"{t} {addr[0]}:{s.getsockname()[1]} | {ln}\n")
