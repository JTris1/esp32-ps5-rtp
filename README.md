# ESP32-S3 PS5 USB headset ⇄ PipeWire RTP bridge

The ESP32-S3 shows up on the PS5 as a class-compliant **USB Audio Class 1.0** headset and passes its audio over Wi-Fi as RTP streams that PipeWire can send and receive directly.

```
PS5 ──USB iso OUT 48k/16-bit/stereo──▶ ESP32-S3 ──RTP L16 (S16BE) 48k/2ch──▶ PipeWire module-rtp-source
PS5 ◀──USB iso IN  48k/16-bit/mono──── ESP32-S3 ◀──RTP L16 (S16BE) 48k/1ch── PipeWire module-rtp-sink
```

## Why the USB format matters

The PS5 accepts **UAC1 only**. It does not see UAC2 DACs, including ones that work fine on a PC. This firmware presents the conservative layout that consoles accept:

| Item | Value |
|---|---|
| Class | UAC 1.0 (bcdADC 1.00), no IAD, device class 0 |
| Speed | Full speed |
| Speaker | AS interface 1, alt 1: PCM, 2 ch, 16-bit, one discrete rate of 48 000 Hz, iso OUT EP 0x01, **adaptive**, 192 B/ms, no feedback endpoint |
| Microphone | AS interface 2, alt 1: PCM, 1 ch, 16-bit, 48 000 Hz, iso IN EP 0x82, async, 96 B/ms |
| Topology | IT(USB) → FU(mute+vol) → OT(Headset 0x0402); IT(Headset 0x0402) → FU(mute+vol) → OT(USB) |
| Controls | FU mute/volume GET_CUR/MIN/MAX/RES + SET_CUR (−60…0 dB), endpoint sampling-freq GET/SET_CUR |

TinyUSB's own audio driver only supports UAC2, so `main/uac1_driver.c` is a small custom UAC1 class driver. It is registered with `usbd_app_driver_get_cb()` and re-arms the iso endpoints from the USB interrupt.

If the PS5 lists the device but doesn't route chat to it, switch the terminal types in menuconfig (*USB device identity → terminal types*) to Speaker + Microphone.

## Clock handling

* **Speaker:** the PS5's USB clock paces the RTP packets, and PipeWire's rtp-source matches its rate to them.
* **Mic:** PipeWire sends on the PC's clock. The ESP32 keeps a jitter buffer (30 ms by default) and reads it with a linear-interpolating resampler. A slow controller trims that resampler by up to ±0.5 % to hold the buffer level. Lost packets are filled with silence based on their RTP timestamps.

## Build & flash (ESP-IDF ≥ 5.1, tested with 5.4)

```sh
. ~/.espressif/tools/activate_idf_v5.4.4.sh   # or your export.sh
idf.py set-target esp32s3
idf.py menuconfig        # "PS5 USB DAC <-> RTP bridge": Wi-Fi SSID/password, RTP IPs/ports
idf.py build flash monitor
```

On a DevKitC-1 there are two USB-C ports. Flash and watch the logs through the **UART** port, and plug the **USB** (native OTG, GPIO19/20) port into the PS5. On the PS5, go to *Settings → Sound → Audio Output* and pick the USB headset. Set *Microphone* there too.

## PipeWire

Copy `pipewire/ps5-rtp.conf` to `~/.config/pipewire/pipewire.conf.d/`, replace `ESP32_IP`, then run `systemctl --user restart pipewire`.

* **Game audio:** an rtp-source on port 46000. By default it listens on multicast 224.0.0.56, which is PipeWire's default group. Unicast is more reliable over Wi-Fi: set `BRIDGE_SPK_DEST_IP` to the PC's IP and `source.ip = "0.0.0.0"`.
* **Mic:** an rtp-sink named "PS5 Microphone" that sends mono S16BE to `ESP32_IP:46002`. Route your mic into it with `pw-link`, qpwgraph or Helvum.
* **SAP:** the ESP32 also announces its stream over SAP every 5 s, so `module-rtp-sap` can discover it automatically. See the end of the config file.

## Web UI

Open `http://ps5-dac.local/`, or the ESP32's IP, from any device on the LAN. It shows:

* **Live stats, refreshed every second:** USB and stream state, packet rates, send errors, mic buffer level against its target (with a 3-minute graph), underruns, lost audio, clock drift, the PS5's volume and mute, Wi-Fi RSSI, per-core CPU load and heap.
* **Hints:** each panel shows a hint naming the setting to change when its numbers go wrong.
* **Settings:** every RTP/SAP setting and the mic jitter buffer apply live and are saved to flash. The USB terminal type is saved but only applies after a reboot, and there's a reboot button for that.

Settings saved from the web UI **take priority over menuconfig** values. After changing menuconfig defaults, click *Restore defaults* to apply them. Wi-Fi credentials are only set in menuconfig, so a typo in the web UI can't lock you out.

The UI has no authentication, so only use it on a trusted network. It runs at low priority on core 1. USB audio is handled in the USB interrupt, and the RTP tasks on core 0 have a higher priority, so the web UI doesn't affect audio.

## Tuning

| Kconfig | Default | Notes |
|---|---|---|
| `BRIDGE_SPK_PTIME_MS` | 4 | Packet size. Lower means less latency but more packets per second. |
| `BRIDGE_MIC_JITTER_MS` | 30 | Raise it if the serial stats show mic underruns. |
| `sess.latency.msec` (PipeWire) | 40 | Receiver buffer for game audio. |

Every 10 s the serial log prints a stats line: speaker throughput, overflow counts, mic buffer level, underruns and drift in ppm.

Wi-Fi power save is turned off and packets are tagged DSCP EF (WMM voice queue). A 5 GHz-capable AP near the PS5 helps, though the S3 itself is 2.4 GHz only.
