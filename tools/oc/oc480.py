import subprocess, time, os
env = dict(os.environ, SSH_ASKPASS='/tmp/tg788/askpass_blank.sh', SSH_ASKPASS_REQUIRE='force', DISPLAY=':0')
SSH = ['ssh','-o','StrictHostKeyChecking=no','-o','UserKnownHostsFile=/dev/null','-o','ConnectTimeout=8','-o','LogLevel=ERROR','-o','PubkeyAuthentication=no','root@192.168.1.1']
def ssh(c): return subprocess.run(SSH+[c], env=env, capture_output=True, text=True, timeout=120).stdout.strip()
def t(c):
    t0 = time.time(); ssh(c); return time.time() - t0
W = "dd if=/dev/zero bs=1M count=32 2>/dev/null | md5sum >/dev/null"
def wr(v): return ssh(f"/tmp/pmcmbox.sh 13 0 6 0 11 {v}; /tmp/pmcmbox.sh 11 0 6 0 11")
def rd(): return ssh("/tmp/pmcmbox.sh 11 0 6 0 11").split('w2=')[-1].split()[0]
ov = min(t("true") for _ in range(3))
print(f"ssh overhead {ov:.2f}s; ch01_cfg now {rd()}")
w600 = min(t(W) for _ in range(2)) - ov
print(f"600 MHz (div 4): {w600:.2f}s  temp {int(ssh('cat /sys/class/hwmon/hwmon0/temp1_input'))/1000:.1f}C")
# 600 -> 480: clear load_en0, mdiv 5 + override, set load_en0 (ch1 half 0x040c kept)
for v in ("0x040C0004", "0x040C8005", "0x040C8405"): wr(v)
print(f"ch01_cfg after switch: {rd()}")
w480 = min(t(W) for _ in range(2)) - ov
print(f"480 MHz (div 5): {w480:.2f}s  ratio {w480/w600:.3f} (expect 1.250)")
# restore 600: clear load_en0, mdiv 4 + override, set load_en0, then drop the override
for v in ("0x040C8005", "0x040C8004", "0x040C8404", "0x040C0404"): wr(v)
print(f"ch01_cfg restored: {rd()}")
w600b = min(t(W) for _ in range(2)) - ov
print(f"600 MHz again:   {w600b:.2f}s  ratio {w600b/w600:.3f} (expect 1.000)")
