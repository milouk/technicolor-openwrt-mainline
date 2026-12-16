import subprocess, time, os
env = dict(os.environ, SSH_ASKPASS='/tmp/tg788/askpass_blank.sh', SSH_ASKPASS_REQUIRE='force', DISPLAY=':0')
SSH = ['ssh','-o','StrictHostKeyChecking=no','-o','UserKnownHostsFile=/dev/null','-o','ConnectTimeout=8','-o','LogLevel=ERROR','-o','PubkeyAuthentication=no','root@192.168.1.1']
def ssh(c): return subprocess.run(SSH+[c], env=env, capture_output=True, text=True, timeout=180).stdout.strip()
def t(c):
    t0 = time.time(); ssh(c); return time.time() - t0
def wr(v): ssh(f"/tmp/pmcmbox.sh 13 0 6 0 11 {v}")
ov = min(t("true") for _ in range(4))
C = "i=0; while [ $i -lt 120000 ]; do i=$((i+1)); done"
a = min(t(C) for _ in range(3)) - ov
for v in ("0x040C0004", "0x040C8003", "0x040C8403"): wr(v)
b = min(t(C) for _ in range(3)) - ov
for v in ("0x040C8003", "0x040C8004", "0x040C8404", "0x040C0404"): wr(v)
c = min(t(C) for _ in range(3)) - ov
print(f"pure-CPU: 600 MHz {a:.2f}s | 800 MHz {b:.2f}s (ratio {b/a:.3f}, ideal 0.750 -> {a/b*600:.0f} MHz effective) | back at 600 {c:.2f}s")
print("ch01_cfg", ssh("/tmp/pmcmbox.sh 11 0 6 0 11").split('w2=')[-1].split()[0], " temp", int(ssh('cat /sys/class/hwmon/hwmon0/temp1_input'))/1000)
