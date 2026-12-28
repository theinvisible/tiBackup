#!/usr/bin/env bash
# Prio-3 real-life verification: build the .debs in a fresh container, install them
# (exercising the postinst log migration), then check log location, systemd unit,
# logrotate/tmpfiles, and the web-hardening behaviour against the running daemon.
# Runs as root inside a debian:13 container; sources are read-only at /src.
set -e
export DEBIAN_FRONTEND=noninteractive
printf '#!/bin/sh\nexit 101\n' > /usr/sbin/policy-rc.d && chmod +x /usr/sbin/policy-rc.d

RC=0
pass(){ echo "  PASS  $1"; }
fail(){ echo "  FAIL  $1"; RC=1; }
chk(){ if eval "$1"; then pass "$2"; else fail "$2"; fi; }

echo "########## 1. install build + check deps ##########"
apt-get update -qq
apt-get install -y --no-install-recommends -qq \
  build-essential cmake debhelper fakeroot devscripts \
  qt6-base-dev qt6-base-dev-tools qt6-httpserver-dev qt6-websockets-dev qt6-tools-dev \
  libpoco-dev libudev-dev libblkid-dev uuid-dev \
  ca-certificates adduser rsync openssh-client openssl \
  logrotate systemd curl python3 iproute2 procps >/tmp/apt.log 2>&1 || { echo "APT FAILED"; tail -30 /tmp/apt.log; exit 1; }

echo "########## 2. seed a pre-0.9 install: logs under /etc/tibackup/logs ##########"
# Simulate an older install whose logs live in the /etc config tree; the postinst
# must migrate these to /var/log/tibackup and remove the old dir.
mkdir -p /etc/tibackup/logs/backup_detail /etc/tibackup/logs/somejob
echo "legacy detail run" > /etc/tibackup/logs/backup_detail/2019-01-01_00-00__legacy.log
echo "legacy rsync"      > /etc/tibackup/logs/somejob/2019-01-01_00-00_0.log
echo "legacy main log"   > /etc/tibackup/logs/tibackup.log

echo "########## 3. build + install tiBackupLib .debs ##########"
cp -a /src/tiBackupLib /build-lib
cp -a /src/tiBackup /build-app
( cd /build-lib/tibackuplib-dev && debuild -us -uc -b ) >/tmp/build-libdev.log 2>&1 || { echo "LIBDEV BUILD FAILED"; tail -40 /tmp/build-libdev.log; exit 1; }
( cd /build-lib && debuild -us -uc -b ) >/tmp/build-lib.log 2>&1 || { echo "LIB BUILD FAILED"; tail -40 /tmp/build-lib.log; exit 1; }
apt-get install -y /build-lib/tibackuplib-dev_*.deb /tibackuplib_*.deb >/tmp/inst-lib.log 2>&1 || { echo "LIB INSTALL FAILED"; tail -30 /tmp/inst-lib.log; exit 1; }

echo "  --- shipped .so (SOVERSION) ---"
ls -l /usr/lib/libtiBackupLib.so* 2>/dev/null || true
chk '[ -e /usr/lib/libtiBackupLib.so.0 ]' "versioned soname libtiBackupLib.so.0 installed"

echo "########## 4. build + install tiBackup .deb (runs postinst migration) ##########"
( cd /build-app && debuild -us -uc -b ) >/tmp/build-app.log 2>&1 || { echo "APP BUILD FAILED"; tail -50 /tmp/build-app.log; exit 1; }
apt-get install -y /tibackup_*.deb >/tmp/inst-app.log 2>&1 || { echo "APP INSTALL FAILED"; tail -40 /tmp/inst-app.log; exit 1; }

echo "########## 5. postinst log migration ##########"
chk '[ -d /var/log/tibackup ]'                                              "/var/log/tibackup created"
chk '[ -f /var/log/tibackup/backup_detail/2019-01-01_00-00__legacy.log ]'  "legacy detail log moved to /var/log/tibackup"
chk '[ -f /var/log/tibackup/somejob/2019-01-01_00-00_0.log ]'              "legacy per-job log moved to /var/log/tibackup"
chk '[ -f /var/log/tibackup/tibackup.log ]'                                "legacy tibackup.log moved to /var/log/tibackup"
chk '[ ! -e /etc/tibackup/logs ]'                                          "old /etc/tibackup/logs removed"

chk 'getent passwd tibackup-web >/dev/null'                                "postinst created user tibackup-web"

echo "########## 6. systemd unit + logrotate + tmpfiles ##########"
UNIT=/usr/lib/systemd/system/tibackupd.service
chk '[ -f "'"$UNIT"'" ]' "systemd unit installed"
if command -v systemd-analyze >/dev/null; then
  # Ignore dependency-resolution noise from the minimal container (it has no
  # systemd-udevd.service unit file, which the unit Requires); we only care that
  # the [Service] directives themselves are valid.
  OUT=$(systemd-analyze verify "$UNIT" 2>&1 || true)
  REAL=$(printf '%s\n' "$OUT" | grep -viE "systemd-udevd\.service|Failed to create .*/start:" | grep -vE '^[[:space:]]*$' || true)
  if [ -z "$REAL" ]; then pass "systemd-analyze verify (directives valid)"; else fail "systemd-analyze verify"; printf '%s\n' "$REAL" | sed 's/^/    /'; fi
  # Match ACTIVE directives (line start), not the omitted-directives comment block.
  OUT=$(systemd-analyze verify /usr/lib/systemd/system/tibackup-web.service 2>&1 || true)
  REAL=$(printf '%s\n' "$OUT" | grep -viE "systemd-udevd\.service|Failed to create .*/start:" | grep -vE '^[[:space:]]*$' || true)
  if [ -z "$REAL" ]; then pass "systemd-analyze verify tibackup-web"; else fail "systemd-analyze verify tibackup-web"; printf '%s\n' "$REAL" | sed 's/^/    /'; fi
  grep -qE "^ProtectSystem=true" "$UNIT" && pass "ProtectSystem present" || fail "ProtectSystem present"
  grep -qE "^[[:space:]]*NoNewPrivileges=" "$UNIT" && fail "NoNewPrivileges must NOT be an active directive (breaks sudo)" || pass "NoNewPrivileges correctly absent (only in the omitted-list comment)"
else
  echo "  (systemd-analyze not available - skipping verify)"
fi
logrotate -d /etc/logrotate.d/tibackup >/tmp/lr.log 2>&1 && grep -q copytruncate /etc/logrotate.d/tibackup \
  && pass "logrotate config parses + copytruncate" || { fail "logrotate config"; sed 's/^/    /' /tmp/lr.log; }
if command -v systemd-tmpfiles >/dev/null; then
  systemd-tmpfiles --dry-run --clean /usr/lib/tmpfiles.d/tibackup.conf >/tmp/tf.log 2>&1 \
    && pass "tmpfiles config parses" || { fail "tmpfiles config"; sed 's/^/    /' /tmp/tf.log; }
fi

echo "########## 7. start the installed daemon ##########"
export TIBACKUP_WEB_PORT=8899
TIBACKUP_WEB_PORT=8899 TIBACKUP_WEB_DOCROOT=/var/lib/tibackup/www /usr/bin/tiBackup >/tmp/daemon.log 2>&1 &
DPID=$!
# The web UI is a process of its own. systemd starts it in a real install; here we do,
# as the user the postinst created. It waits for the daemon's socket by itself.
runuser -u tibackup-web -- /usr/lib/tibackup/tibackup-web >/tmp/web.log 2>&1 &
for i in $(seq 1 30); do
  curl -sk -o /dev/null "https://127.0.0.1:8899/api/auth/status" 2>/dev/null && break
  kill -0 $DPID 2>/dev/null || { echo "daemon died:"; cat /tmp/daemon.log; exit 1; }
  sleep 1
done
chk '[ -f /var/log/tibackup/tibackup.log ]' "daemon writes tibackup.log under /var/log/tibackup"

echo "########## 7b. privilege separation: web UI process vs. root daemon ##########"
WPID=$(pgrep -x tibackup-web)
SOCK=/run/tibackup/web.sock
chk '[ "$(ps -o user:20= -p $WPID | tr -d " ")" = tibackup-web ]'  "web UI process runs as tibackup-web"
chk '! id -nG tibackup-web | tr " " "\n" | grep -qx tibackup'                    "tibackup-web is not in the script user's group"
# By uid: without CAP_SYS_PTRACE ss cannot name other users' processes. ss prints no
# uid at all for sockets owned by root.
WUID=$(id -u tibackup-web); LISTEN=$(ss -ltneH)
chk 'echo "$LISTEN" | grep ":8899 " | grep -q "uid:$WUID "'        "tibackup-web owns the TCP listener"
chk '! echo "$LISTEN" | grep -v "uid:"'                            "nothing running as root listens on TCP"
chk '[ "$(stat -c "%U:%G %a" $SOCK)" = "root:tibackup-web 660" ]'  "socket is root:tibackup-web 0660"
chk '! ldd /usr/bin/tiBackup | grep -q HttpServer' "root daemon does not link the HTTP server"
for f in /etc/tibackup/main.conf /etc/tibackup/pki/tibackup-web.key /var/log/tibackup/tibackup.log; do
  chk "[ -f $f ] && ! runuser -u tibackup-web -- cat $f >/dev/null 2>&1" "tibackup-web cannot read $f"
done
# Prints the first bytes the daemon sends to a new peer: HELLO, REJECTED or DENIED.
cat > /tmp/peer.py <<'EOP'
import socket
s = socket.socket(socket.AF_UNIX); s.settimeout(5)
try: s.connect("/run/tibackup/web.sock")
except PermissionError: print("DENIED")
else:
    try: print("HELLO" if s.recv(16) else "REJECTED")
    except ConnectionResetError: print("REJECTED")
EOP
chmod 644 /tmp/peer.py
chk '[ "$(runuser -u tibackup-web -- python3 /tmp/peer.py)" = HELLO ]'  "socket accepts tibackup-web"
chk '[ "$(runuser -u tibackup -- python3 /tmp/peer.py)" = DENIED ]'     "socket denies the script user"
chk '[ "$(runuser -u nobody -- python3 /tmp/peer.py)" = DENIED ]'       "socket denies nobody"
# root passes the file permissions, so this one exercises the peer-credential check.
chk '[ "$(python3 /tmp/peer.py)" = REJECTED ]'                          "peer-credential check rejects any other uid"
chk '! /usr/lib/tibackup/tibackup-web 2>/dev/null'                      "tibackup-web refuses to run as root"

echo "########## 7c. first-run setup needs the code that only root can read ##########"
CODE=$(tr -d '\r' </tmp/inst-app.log | sed -n 's/^ *Setup code: *//p')   # dpkg runs in a pty
grep -A2 "set the admin password in the web UI" /tmp/inst-app.log | sed 's/^/    /' || true
chk '[ -n "$CODE" ]'                                                   "installation shows the setup code"
chk 'grep -q "Address: *https://$(hostname):8877/" /tmp/inst-app.log'  "installation shows the address"
chk '[ "$(tiBackup --setup-code | sed -n "s/^ *Setup code: *//p")" = "$CODE" ]' "tiBackup --setup-code shows the same code"
chk '! runuser -u tibackup-web -- /usr/bin/tiBackup --setup-code 2>/dev/null | grep -q code' "tibackup-web cannot read the code"
chk '[ "$(stat -c "%U %a" /etc/tibackup/setup-code)" = "root 600" ] && ! runuser -u tibackup-web -- cat /etc/tibackup/setup-code 2>/dev/null' "the code file is root-only"
chk '! grep -rq "$CODE" /var/log/tibackup'                             "the code is not in the tiBackup log"
LAN=$(hostname -I | cut -d" " -f1)
post() { curl -sk -o /dev/null -w "%{http_code}" -d "$1" "https://$LAN:8899/api/setup"; }
chk '[ "$(post "{\"password\":\"take-it-over\"}")" = 403 ]'          "setup over the network without the code is refused"

echo "########## 8. web hardening: SMTP write-only, From, CSP header, cookie ##########"
python3 /test/api-test.py || RC=1

chk '[ -z "$(tiBackup --setup-code 2>/dev/null)" ]'                      "no setup code once a password is set"
chk '! grep -rq "$CODE" /etc/tibackup'                                 "the used code is gone"

echo "  --- raw headers (CSP + Set-Cookie) ---"
HDRS=$(curl -skD - -o /dev/null "https://127.0.0.1:8899/")
echo "$HDRS" | grep -i "content-security-policy" | sed 's/^/    /' || true
echo "$HDRS" | grep -iq "content-security-policy:.*frame-ancestors 'none'" \
  && pass "CSP is a real HTTP header with frame-ancestors 'none'" || fail "CSP HTTP header"

# Session cookie Max-Age must be coupled to web/session_ttl (default 3600 here).
LOGIN_HDRS=$(curl -skD - -o /dev/null -X POST -H 'Content-Type: application/json' \
  -d '{"password":"e2e-admin-pw"}' "https://127.0.0.1:8899/api/auth/login")
echo "$LOGIN_HDRS" | grep -i "set-cookie" | sed 's/^/    /' || true
echo "$LOGIN_HDRS" | grep -iq "set-cookie:.*tibackup_sid=.*max-age=3600" \
  && pass "session cookie Max-Age coupled to session_ttl (3600)" || fail "cookie Max-Age"

echo "########## 9. config-pointer migration on daemon restart ##########"
kill $DPID 2>/dev/null || true; sleep 1
# Simulate a config that still points logs at the legacy /etc location.
sed -i 's#^logs=/var/log/tibackup#logs=/etc/tibackup/logs#' /etc/tibackup/main.conf
echo "  before: $(sed -n 's/^logs=//p' /etc/tibackup/main.conf | head -1)"
TIBACKUP_WEB_PORT=8899 TIBACKUP_WEB_DOCROOT=/var/lib/tibackup/www /usr/bin/tiBackup >/tmp/daemon2.log 2>&1 &
DPID2=$!
# The web UI is a process of its own. systemd starts it in a real install; here we do,
# as the user the postinst created. It waits for the daemon's socket by itself.
runuser -u tibackup-web -- /usr/lib/tibackup/tibackup-web >/tmp/web2.log 2>&1 &
for i in $(seq 1 30); do curl -sk -o /dev/null "https://127.0.0.1:8899/api/auth/status" 2>/dev/null && break; sleep 1; done
AFTER=$(sed -n 's/^logs=//p' /etc/tibackup/main.conf | head -1)
echo "  after:  $AFTER"
chk '[ "'"$AFTER"'" = "/var/log/tibackup" ]' "paths/logs migrated off /etc on daemon start"
kill $DPID2 2>/dev/null || true

if [ $RC -ne 0 ]; then echo "--- daemon.log tail ---"; tail -20 /tmp/daemon.log; echo "--- web.log tail ---"; tail -20 /tmp/web.log; fi
echo "########## RESULT: $([ $RC -eq 0 ] && echo PASS || echo FAIL) ##########"
exit $RC
