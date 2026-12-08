#!/usr/bin/env python3
"""peek.py <seconds> <guest addr hex>[,<addr>...] : run the game headless (like run-headless.sh) and print the dwords at those
guest addresses every 5 s (reads /proc/<pid>/mem; the game is our child, so ptrace_scope=1 allows it)."""
import os, subprocess, sys, time, struct
secs = int(sys.argv[1]); addrs = [int(a, 16) for a in sys.argv[2].split(',')]
env = dict(os.environ, FO2RE_CREDIT="FlatOut 2 Android port by VinTeRuS", FO2RE_AUDIO="0", FO2RE_WINDOWED="1",
           SDL_VIDEODRIVER="x11", MESA_VK_WSI_DEBUG="sw", SDL_AUDIODRIVER="dummy", FO2RE_IGNORE_FOCUS="1")
env.update({k: v for k, v in os.environ.items() if k.startswith("FO2RE_")})
os.chdir(os.path.expanduser("~/flatout2-re-data/native_run"))
p = subprocess.Popen(["xvfb-run", "-a", "-s", "-screen 0 1280x720x24", os.path.expanduser("~/flatout2-re/build/native/fo2-native"),
                      os.path.expanduser("~/flatout2-re-data/game")], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
def child_pid():
    out = subprocess.run(["pgrep", "-f", "build/native/fo2-native"], capture_output=True, text=True).stdout.split()
    return [int(x) for x in out if int(x) != p.pid and "xvfb" not in open(f"/proc/{x}/cmdline").read()][:1]
t0 = time.time()
while time.time() - t0 < secs:
    time.sleep(5)
    pids = child_pid()
    if not pids: break
    try:
        with open(f"/proc/{pids[0]}/mem", "rb") as m:
            vals = []
            for a in addrs:
                m.seek(0x1000000000 + a); vals.append(struct.unpack("<I", m.read(4))[0])
        print(f"t={time.time()-t0:4.0f}s", " ".join(f"{v:08x}" for v in vals), flush=True)
    except Exception as e:
        print("err", e); break
subprocess.run(["pkill", "-KILL", "-f", "build/native/fo2-native"])
