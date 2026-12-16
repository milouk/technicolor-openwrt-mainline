import subprocess, time, os
env = dict(os.environ, SSH_ASKPASS='/tmp/tg788/askpass_blank.sh', SSH_ASKPASS_REQUIRE='force', DISPLAY=':0')
SSH = ['ssh','-o','StrictHostKeyChecking=no','-o','UserKnownHostsFile=/dev/null','-o','ConnectTimeout=8','-o','LogLevel=ERROR','-o','PubkeyAuthentication=no','root@192.168.1.1']
def ssh(c, to=120):
    try: return subprocess.run(SSH+[c], env=env, capture_output=True, text=True, timeout=to).stdout.strip()
    except subprocess.TimeoutExpired: return "TIMEOUT"
def t(c):
    t0 = time.time(); r = ssh(c); return time.time() - t0, r
W = "dd if=/dev/zero bs=1M count=32 2>/dev/null | md5sum"
def wr(v): return ssh(f"/tmp/pmcmbox.sh 13 0 6 0 11 {v}")
def rd(): return ssh("/tmp/pmcmbox.sh 11 0 6 0 11").split('w2=')[-1].split()[0]
def temp(): r = ssh('cat /sys/class/hwmon/hwmon0/temp1_input'); return f"{int(r)/1000:.1f}C" if r.isdigit() else r
ov = min(t("true")[0] for _ in range(3))
w6 = [t(W) for _ in range(3)]; ref = w6[0][1].split()[0]
b600 = min(x[0] for x in w6) - ov
print(f"600 MHz baseline: {b600:.2f}s  md5 {ref[:12]}  temp {temp()}")
for v in ("0x040C0004", "0x040C8003", "0x040C8403"): wr(v)
print(f"-> div 3 written, ch01_cfg {rd()}")
ok = True
for i in range(5):
    d, r = t(W)
    good = r.split()[0] == ref if r and r != "TIMEOUT" else False
    print(f"  800 MHz run {i+1}: {d-ov:.2f}s ratio {(d-ov)/b600:.3f} (expect 0.750)  md5 {'OK' if good else 'BAD/'+r[:20]}  temp {temp()}")
    if not good: ok = False; break
if ok:
    print("  stress: both threads md5 loop 30 s ...")
    r = ssh("for k in 1 2; do (i=0; while [ $i -lt 6 ]; do dd if=/dev/zero bs=1M count=32 2>/dev/null | md5sum; i=$((i+1)); done) & done; wait", to=180)
    sums = set(l.split()[0] for l in r.splitlines() if l.strip())
    print(f"  stress md5 results: {len(r.splitlines())} runs, distinct sums {len(sums)} ({'all match' if sums == {ref} else 'MISMATCH '+str(sums)})  temp {temp()}")
for v in ("0x040C8003", "0x040C8004", "0x040C8404", "0x040C0404"): wr(v)
print(f"restored ch01_cfg {rd()}  temp {temp()}")
d, r = t(W); print(f"600 MHz after: {d-ov:.2f}s ratio {(d-ov)/b600:.3f}")
