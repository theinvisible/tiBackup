#!/usr/bin/env python3
# SSH-server backup + hotplug-job setup against the installed daemon (in-container).
# Run once: does the full SSH flow (create server -> pin host key -> job -> run ->
# assert finished), then creates the hotplug job (the shell replugs its disk and
# verifies the auto-run via the detail log).
import json, os, ssl, sys, time, urllib.error, urllib.request, http.cookiejar, subprocess

PORT = os.environ.get("PORT", "8899")
UUID1 = os.environ["UUID1"]          # ssh backup target (attached)
UUID2 = os.environ["UUID2"]          # hotplug backup target (detached)
KEY   = os.environ.get("SSH_KEY", "/root/.ssh/tibackup_e2e")

ctx = ssl.create_default_context(); ctx.check_hostname = False; ctx.verify_mode = ssl.CERT_NONE
cj = http.cookiejar.CookieJar()
op = urllib.request.build_opener(urllib.request.HTTPSHandler(context=ctx),
                                 urllib.request.HTTPCookieProcessor(cj))
BASE = "https://127.0.0.1:%s" % PORT
csrf = None
def call(m, p, body=None, timeout=120):
    d = json.dumps(body).encode() if body is not None else None
    r = urllib.request.Request(BASE + p, data=d, method=m)
    if d is not None: r.add_header("Content-Type", "application/json")
    if csrf: r.add_header("X-CSRF-Token", csrf)
    try:
        x = op.open(r, timeout=timeout); return x.status, x.read().decode()
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode()

passed = failed = 0
def check(c, m):
    global passed, failed
    print(("  PASS  " if c else "  FAIL  ") + m)
    passed += 1 if c else 0; failed += 0 if c else 1

def setup_code():
    """The one-time code for the first-run setup; needs root, as in a real install."""
    out = subprocess.check_output(["tiBackup", "--setup-code"], text=True, stderr=subprocess.DEVNULL)
    return out.split("Setup code:")[1].split()[0]

st = json.loads(call("GET", "/api/auth/status")[1])
txt = call("POST", "/api/setup", {"password": "e2e-admin-pw", "code": setup_code()})[1] if st.get("setupRequired") \
      else call("POST", "/api/auth/login", {"password": "e2e-admin-pw"})[1]
csrf = json.loads(txt)["csrf"]

# Enable debug logging so the udev observer's diagnostics (Polling / status: add /
# print_device) land in tibackup.log for the hotplug step to inspect.
call("PUT", "/api/prefs", {"debug": True})

# --- SSH server: create, then pin its host key via /api/ssh/test -------------------
st, body = call("POST", "/api/ssh", {"name": "e2e-ssh", "host": "127.0.0.1", "port": 22,
                                     "username": "root", "keyfile": KEY})
check(st == 200, "SSH server created (got %s)" % st)
suuid = json.loads(body)["uuid"]

SRV = {"uuid": suuid, "name": "e2e-ssh", "host": "127.0.0.1", "port": 22,
       "username": "root", "keyfile": KEY}
def ssh_test(**extra):
    st, body = call("POST", "/api/ssh/test", dict({"uuid": suuid}, **extra))
    return json.loads(body) if st == 200 else {"http": st}

# Unknown host: the key is shown, but there is no login until it is confirmed.
tr = ssh_test()
check(tr.get("state") == "unpinned" and tr.get("ok") is False and tr.get("fingerprint"),
      "SSH test of an unknown host asks for confirmation (%r)" % tr.get("state"))
hostkey = tr.get("hostkey", "")
check(ssh_test().get("state") == "unpinned", "testing alone does not pin the host key")
tr = ssh_test(hostkey=hostkey)
check(tr.get("state") == "ok" and tr.get("ok") is True,
      "SSH test OK with the confirmed key (%r)" % tr.get("message"))
check(call("PUT", "/api/ssh/" + suuid, dict(SRV, hostkey=hostkey))[0] == 200, "host key pinned by saving")
check(ssh_test().get("ok") is True, "SSH test OK with the pinned key")

# A different key: warn, no login, keep the pinned one.
other = subprocess.check_output("rm -f /tmp/hk*; ssh-keygen -q -t ed25519 -N '' -f /tmp/hk; cut -d' ' -f1,2 /tmp/hk.pub",
                                shell=True, text=True).strip()
tr = ssh_test(hostkey="127.0.0.1 " + other)
check(tr.get("state") == "mismatch" and tr.get("ok") is False and tr.get("expected"),
      "changed host key is reported (%r)" % tr.get("state"))
check(ssh_test().get("ok") is True, "the pinned key is untouched by that")

# Option injection as root (fixed in 0.9.4)
st, _ = call("POST", "/api/ssh/test", {"host": "127.0.0.1", "port": 22, "username": "-oProxyCommand=touch /tmp/pwned;#"})
check(st == 400 and not os.path.exists("/tmp/pwned"), "user name starting with an ssh option is rejected (%s)" % st)

# --- job that pulls /srv/testdata over SSH onto the loop-ext4 target (UUID1) --------
sshjob = {"name": "e2e-sshjob", "device": "loop", "partition_uuid": UUID1,
          "backupdirs": [], "intervalType": 0, "pbs": False, "save_log": True,
          "ssh": True, "ssh_targets": [{"server_uuid": suuid,
              "backupdirs": [{"source": "/srv/testdata/", "dest": "%MNTBACKUPDIR%/ssh"}]}]}
check(call("POST", "/api/jobs", sshjob)[0] == 200, "SSH job created")
check(call("POST", "/api/jobs/e2e-sshjob/start")[0] == 200, "SSH job started")

status = None
for _ in range(120):
    time.sleep(1)
    s, t = call("GET", "/api/jobs/e2e-sshjob")
    if s == 200:
        status = json.loads(t).get("status")
        if status not in ("running", "waiting", "standby"): break
print("  ssh job final status:", status)
check(status == "finished", "SSH job finished (mount + rsync-over-ssh ok): %r" % status)

# --- one unreadable source is enough for the job to count as failed ----------------
badjob = {"name": "e2e-badjob", "device": "loop", "partition_uuid": UUID1,
          "backupdirs": [{"source": "/src-data/", "dest": "%MNTBACKUPDIR%/ok"},
                         {"source": "/does/not/exist", "dest": "%MNTBACKUPDIR%/bad"}],
          "intervalType": 0, "pbs": False, "ssh": False}
check(call("POST", "/api/jobs", badjob)[0] == 200, "job with a missing source created")
call("POST", "/api/jobs/e2e-badjob/start")
for _ in range(60):
    time.sleep(1)
    status = json.loads(call("GET", "/api/jobs/e2e-badjob")[1]).get("status")
    if status not in ("running", "waiting", "standby"): break
check(status == "failed", "incomplete backup is reported as failed: %r" % status)
mounted = json.loads(call("GET", "/api/devices/partition/" + UUID1)[1]).get("mounted")
check(mounted is False, "drive is unmounted afterwards")

# --- four jobs at once: three share a disk (two of them a partition), one does not ---
# Before 0.9.4 q-first unmounted the drive while the script of q-script was running, and
# the latter then backed up to the system disk and reported success.
call("PUT", "/api/scripts", {"path": "slow.sh", "content": "#!/bin/sh\nsleep 5\n"})
queue = {"q-first": (os.environ["UUID3A"], ""), "q-script": (os.environ["UUID3A"], "slow.sh"),
         "q-other": (os.environ["UUID3B"], ""), "q-free": (UUID1, "slow.sh")}
for n, (uuid, script) in queue.items():
    call("POST", "/api/jobs", {"name": n, "device": "loop", "partition_uuid": uuid, "intervalType": 0,
         "pbs": False, "ssh": False, "scriptBeforeBackup": script,
         "backupdirs": [{"source": "/src-data/", "dest": "%MNTBACKUPDIR%/" + n}]})
queued = [n for n in queue if json.loads(call("POST", "/api/jobs/%s/start" % n)[1]).get("queued")]
check(len(queued) == 2 and "q-free" not in queued, "jobs for a busy disk are queued: %r" % queued)
together, overlap = False, False
for _ in range(300):
    st = {j["name"]: j["status"] for j in json.loads(call("GET", "/api/jobs")[1]) if j["name"] in queue}
    shared = [n for n in st if st[n] == "running" and n != "q-free"]
    overlap = overlap or len(shared) > 1
    together = together or (len(shared) == 1 and st["q-free"] == "running")
    if not any(s in ("running", "waiting", "standby") for s in st.values()): break
    time.sleep(0.1)
check(not overlap, "never two backups on the same disk")
check(together, "the other disk is backed up at the same time")
check(all(s == "finished" for s in st.values()), "all of them finish: %r" % st)

# --- target on a logical partition ---------------------------------------------------
devs = [p for d in json.loads(call("GET", "/api/devices")[1]) for p in d["partitions"]]
check(any(p["uuid"] == os.environ["UUID4"] and p["name"].endswith("p5") for p in devs), "logical partition 5 is listed")
call("POST", "/api/jobs", {"name": "e2e-logical", "device": "loop", "partition_uuid": os.environ["UUID4"], "intervalType": 0,
     "pbs": False, "ssh": False, "backupdirs": [{"source": "/src-data/", "dest": "%MNTBACKUPDIR%/e2e-logical"}]})
call("POST", "/api/jobs/e2e-logical/start")
for _ in range(60):
    time.sleep(1)
    status = json.loads(call("GET", "/api/jobs/e2e-logical")[1]).get("status")
    if status not in ("running", "waiting", "standby"): break
check(status == "finished", "backup to a logical partition: %r" % status)

# --- hotplug job: created now, RUN automatically by the shell's re-attach ----------
hpjob = {"name": "e2e-hpjob", "device": "loop", "partition_uuid": UUID2,
         "backupdirs": [{"source": "/src-data/", "dest": "%MNTBACKUPDIR%/hp"}],
         "intervalType": 0, "pbs": False, "ssh": False, "save_log": True,
         "start_backup_on_hotplug": True}
check(call("POST", "/api/jobs", hpjob)[0] == 200, "hotplug job created (start_backup_on_hotplug)")

print("\n%d passed, %d failed" % (passed, failed))
sys.exit(1 if failed else 0)
