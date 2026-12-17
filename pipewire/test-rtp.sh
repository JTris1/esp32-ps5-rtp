#!/usr/bin/env bash
# Temporary PipeWire RTP endpoints for testing the ESP32 PS5 bridge.
#
# Runs a separate PipeWire client process that loads rtp-source and rtp-sink
# into your running PipeWire. Nothing is installed: press Ctrl-C and the
# nodes disappear.
#
#   ./test-rtp.sh            game audio from the PS5 plays on your default output
#   ./test-rtp.sh --mic      also sends your default microphone to the PS5
#
# Environment overrides: ESP32_IP, IFACE, SPK_GROUP, SPK_PORT, MIC_PORT, LATENCY_MS
set -euo pipefail

ESP32_IP="${ESP32_IP:-192.168.4.236}"
SPK_GROUP="${SPK_GROUP:-224.0.0.56}"   # BRIDGE_SPK_DEST_IP in the firmware (multicast default)
SPK_PORT="${SPK_PORT:-46000}"          # BRIDGE_SPK_DEST_PORT
MIC_PORT="${MIC_PORT:-46002}"          # BRIDGE_MIC_LISTEN_PORT
LATENCY_MS="${LATENCY_MS:-40}"
# Interface that routes to the ESP32 (used for the multicast join)
IFACE="${IFACE:-$(ip -o route get "$ESP32_IP" | sed -n 's/.* dev \([^ ]*\).*/\1/p')}"

WITH_MIC=0
[[ "${1:-}" == "--mic" ]] && WITH_MIC=1

CONF="$(mktemp --suffix=.conf /tmp/ps5-rtp-XXXXXX)"
PIDS=()
cleanup() {
    trap - EXIT INT TERM
    for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
    wait 2>/dev/null || true
    rm -f "$CONF"
    echo "stopped, RTP nodes removed"
}
trap cleanup EXIT INT TERM

cat > "$CONF" <<EOF
context.properties = { log.level = 2 }
context.spa-libs = {
    audio.convert.* = audioconvert/libspa-audioconvert
    support.*       = support/libspa-support
}
context.modules = [
    { name = libpipewire-module-rt flags = [ ifexists nofail ] }
    { name = libpipewire-module-protocol-native }
    { name = libpipewire-module-client-node }
    { name = libpipewire-module-adapter }

    # PS5 game/chat audio: ESP32 -> this PC
    { name = libpipewire-module-rtp-source
      args = {
          local.ifname      = "$IFACE"
          source.ip         = "$SPK_GROUP"
          source.port       = $SPK_PORT
          sess.latency.msec = $LATENCY_MS
          sess.ignore-ssrc  = true
          sess.media        = "audio"
          audio.format      = "S16BE"
          audio.rate        = 48000
          audio.channels    = 2
          audio.position    = [ FL FR ]
          stream.props = {
              node.name        = "ps5-game-audio"
              node.description = "PS5 Game Audio (RTP)"
          }
      }
    }

    # Microphone: this PC -> ESP32 -> PS5
    { name = libpipewire-module-rtp-sink
      args = {
          local.ifname     = "$IFACE"
          destination.ip   = "$ESP32_IP"
          destination.port = $MIC_PORT
          net.mtu          = 1280
          sess.min-ptime   = 2
          sess.max-ptime   = 10
          sess.name        = "PS5 Microphone"
          sess.media       = "audio"
          audio.format     = "S16BE"
          audio.rate       = 48000
          audio.channels   = 1
          audio.position   = [ MONO ]
          stream.props = {
              media.class      = "Audio/Sink"
              node.name        = "ps5-mic"
              node.description = "PS5 Microphone (RTP)"
          }
      }
    }
]
EOF

echo "ESP32 $ESP32_IP via $IFACE"
echo "  game audio: listening on $SPK_GROUP:$SPK_PORT -> default output"
echo "  mic:        sink 'ps5-mic' -> $ESP32_IP:$MIC_PORT"

pipewire -c "$CONF" &
PIDS+=($!)
sleep 1

if (( WITH_MIC )); then
    # Feed the default microphone into the ps5-mic sink (downmixed to mono).
    pw-loopback -n ps5-mic-feed -c 1 -m '[ MONO ]' -P ps5-mic \
        -i 'node.description="PS5 mic feed" stream.dont-remix=false' &
    PIDS+=($!)
    echo "  default microphone -> ps5-mic"
else
    echo "  (run with --mic, or route an app/mic into 'PS5 Microphone (RTP)', to talk to the PS5)"
fi

echo "Ctrl-C to stop."
wait "${PIDS[0]}"
