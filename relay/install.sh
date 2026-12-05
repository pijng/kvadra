#!/usr/bin/env bash
# kvadra-relay installer for Ubuntu/Debian.
#
#   sudo ./install.sh [--port N] [domain]
#
# Installs build dependencies, builds the relay with cgo/libopus, creates the
# service user, a self-signed TLS certificate (10 years, SAN = public IP and
# the optional domain), a random relay key, /etc/kvadra-relay/config.json and
# the systemd unit. Re-running it upgrades the binary and keeps every secret.
set -euo pipefail

APP=kvadra-relay
ETC=/etc/kvadra-relay
STATE=/var/lib/kvadra-relay
BIN=/usr/local/bin/$APP
SVC_USER=kvadra-relay
PORT=8443
DOMAIN=""
PORT_GIVEN=0

usage() { echo "usage: $0 [--port N] [domain]"; }

while [ $# -gt 0 ]; do
  case "$1" in
    --port) PORT="${2:?--port needs a value}"; PORT_GIVEN=1; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    --) shift; break ;;
    -*) echo "unknown option: $1" >&2; usage; exit 1 ;;
    *) DOMAIN="$1"; shift ;;
  esac
done

case "$PORT" in
  ''|*[!0-9]*) echo "invalid port: $PORT" >&2; exit 1 ;;
esac

if [ "$(id -u)" -ne 0 ]; then
  echo "run as root: sudo $0 $*" >&2
  exit 1
fi
if ! command -v apt-get >/dev/null 2>&1; then
  echo "this installer targets Ubuntu/Debian (apt-get not found)" >&2
  exit 1
fi
if ! command -v systemctl >/dev/null 2>&1; then
  echo "systemd not found" >&2
  exit 1
fi

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [ ! -f "$HERE/kvadra-relay.service" ] || [ ! -d "$HERE/cmd/kvadra-relay" ]; then
  echo "run install.sh from the relay/ source directory" >&2
  exit 1
fi

version_ge() { # $1 >= $2?
  [ "$(printf '%s\n%s\n' "$2" "$1" | sort -V | head -n1)" = "$2" ]
}

echo "==> installing build dependencies"
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends \
  ca-certificates curl openssl pkg-config build-essential \
  libopus-dev libopusfile-dev

echo "==> checking Go toolchain"
GO_BIN="$(command -v go || true)"
if [ -n "$GO_BIN" ] && version_ge "$("$GO_BIN" env GOVERSION 2>/dev/null | sed 's/^go//')" "1.24"; then
  echo "    using $("$GO_BIN" version)"
else
  echo "    installing the current Go toolchain (pion/webrtc v4 needs Go >= 1.24)"
  GO_VER="$(curl -fsSL 'https://go.dev/VERSION?m=text' | head -n1)"
  ARCH="$(dpkg --print-architecture)"
  case "$ARCH" in
    amd64|arm64) ;;
    *) echo "unsupported architecture: $ARCH" >&2; exit 1 ;;
  esac
  TMP="$(mktemp -d)"
  trap 'rm -rf "$TMP"' EXIT
  curl -fsSL "https://go.dev/dl/${GO_VER}.linux-${ARCH}.tar.gz" -o "$TMP/go.tgz"
  rm -rf /usr/local/go
  tar -C /usr/local -xzf "$TMP/go.tgz"
  export PATH="/usr/local/go/bin:$PATH"
  ln -sf /usr/local/go/bin/go /usr/local/bin/go
  ln -sf /usr/local/go/bin/gofmt /usr/local/bin/gofmt
  echo "    installed $GO_VER"
fi

echo "==> building $APP"
cd "$HERE"
CGO_ENABLED=1 GOTOOLCHAIN=auto go build -trimpath -ldflags "-s -w" -o "$BIN" ./cmd/kvadra-relay
chmod 0755 "$BIN"

echo "==> preparing service user and directories"
if ! id -u "$SVC_USER" >/dev/null 2>&1; then
  useradd --system --home-dir "$STATE" --shell /usr/sbin/nologin "$SVC_USER"
fi
install -d -o root -g "$SVC_USER" -m 0750 "$ETC"
install -d -o "$SVC_USER" -g "$SVC_USER" -m 0700 "$STATE"

CONFIG="$ETC/config.json"
KEY=""
if [ -f "$CONFIG" ]; then
  KEY="$(sed -n 's/.*"key"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$CONFIG" | head -n1)"
  if [ -z "$KEY" ]; then
    echo "$CONFIG has no key; refusing to continue" >&2
    exit 1
  fi
  if [ "$PORT_GIVEN" -eq 1 ]; then
    sed -i "s|\"listen\"[[:space:]]*:[[:space:]]*\"[^\"]*\"|\"listen\": \":$PORT\"|" "$CONFIG"
    echo "    updated listen to :$PORT in $CONFIG"
  else
    FOUND_PORT="$(grep -o '"listen"[^,]*' "$CONFIG" | grep -o '[0-9][0-9]*' | tail -n1 || true)"
    if [ -n "$FOUND_PORT" ]; then
      PORT="$FOUND_PORT"
    fi
  fi
  echo "    keeping existing $CONFIG"
fi

# Public IP is used for the certificate SAN and the printed URL.
IP=""
for url in https://api.ipify.org https://ifconfig.me/ip https://icanhazip.com; do
  IP="$(curl -4 -fsS --max-time 5 "$url" 2>/dev/null | tr -d '[:space:]' || true)"
  [ -n "$IP" ] && break
done
if [ -z "$IP" ]; then
  IP="$(hostname -I 2>/dev/null | awk '{print $1}')"
fi

if [ ! -s "$ETC/cert.pem" ] || [ ! -s "$ETC/key.pem" ]; then
  echo "==> generating self-signed TLS certificate (10 years)"
  if [ -z "$IP" ]; then
    echo "cannot detect the public IP; pass a domain as the argument" >&2
    exit 1
  fi
  SAN="IP:$IP"
  if [ -n "$DOMAIN" ]; then
    SAN="$SAN,DNS:$DOMAIN"
  fi
  SAN="$SAN,DNS:localhost,IP:127.0.0.1"
  openssl req -x509 -newkey rsa:2048 -nodes -sha256 -days 3650 \
    -keyout "$ETC/key.pem" -out "$ETC/cert.pem" \
    -subj "/CN=kvadra-relay" \
    -addext "basicConstraints=critical,CA:TRUE" \
    -addext "keyUsage=critical,digitalSignature,keyEncipherment,keyCertSign" \
    -addext "extendedKeyUsage=serverAuth" \
    -addext "subjectAltName=$SAN" >/dev/null 2>&1
  chown root:"$SVC_USER" "$ETC/cert.pem" "$ETC/key.pem"
  chmod 0640 "$ETC/cert.pem" "$ETC/key.pem"
  echo "    SAN: $SAN"
else
  echo "    keeping existing certificate"
fi

if [ -z "$KEY" ]; then
  KEY="$(openssl rand -hex 16)"
fi

if [ ! -f "$CONFIG" ]; then
  echo "==> writing $CONFIG"
  umask 027
  cat > "$CONFIG" <<EOF
{
  "listen": ":$PORT",
  "key": "$KEY",
  "cert_file": "$ETC/cert.pem",
  "key_file": "$ETC/key.pem",
  "cookie_file": "$STATE/cookie.json",
  "log_level": "info",
  "tls_fingerprint": "chrome",
  "default_voice": "cove"
}
EOF
  chown root:"$SVC_USER" "$CONFIG"
  chmod 0640 "$CONFIG"
else
  chown root:"$SVC_USER" "$CONFIG"
  chmod 0640 "$CONFIG"
fi

echo "==> installing systemd unit and docs"
install -d -m 0755 /usr/share/doc/kvadra-relay
if [ -f "$HERE/README.md" ]; then
  install -m 0644 "$HERE/README.md" /usr/share/doc/kvadra-relay/README.md
fi
install -m 0644 "$HERE/kvadra-relay.service" /etc/systemd/system/kvadra-relay.service
systemctl daemon-reload
systemctl enable "$APP" >/dev/null

if command -v ufw >/dev/null 2>&1 && ufw status 2>/dev/null | grep -q '^Status: active'; then
  ufw allow "$PORT/tcp" >/dev/null
  echo "==> ufw: allowed $PORT/tcp"
fi

echo "==> starting $APP"
systemctl restart "$APP"
sleep 1
if ! systemctl is-active --quiet "$APP"; then
  echo "ERROR: $APP did not start; last journal lines:" >&2
  journalctl -u "$APP" -n 20 --no-pager >&2 || true
  exit 1
fi

if command -v curl >/dev/null 2>&1; then
  if curl -kfsS --max-time 5 "https://127.0.0.1:$PORT/healthz" >/dev/null 2>&1; then
    echo "==> TLS health check: ok"
  else
    echo "==> WARNING: https://127.0.0.1:$PORT/healthz did not answer"
  fi
fi

IP_FOR_URL="$IP"
if [ -z "${IP_FOR_URL:-}" ]; then
  IP_FOR_URL="$(hostname -I 2>/dev/null | awk '{print $1}')"
fi
HOSTNAME_FOR_URL="${DOMAIN:-$IP_FOR_URL}"

cat <<EOF

============================================================
kvadra-relay установлен и запущен.

URL для платы:   wss://$HOSTNAME_FOR_URL:$PORT/voice
Ключ (Bearer):   $KEY

Сертификат для платы (вставьте в поле "certificate"):
$(cat "$ETC/cert.pem")

Дальше:
  1. Положите cookie ChatGPT (один раз; можно прислать её в hello с платы):
     sudo -u $SVC_USER $BIN -config $CONFIG -set-cookie '<Cookie header>'
  2. Проверьте сессию:
     sudo -u $SVC_USER $BIN -config $CONFIG -check
  3. Логи:    journalctl -u $APP -f
     Статус:  systemctl status $APP
============================================================
EOF
