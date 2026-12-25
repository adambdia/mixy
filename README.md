<div align="center">

# Mixy

**A USB dial for mixing game and chat audio on the fly.**

A DIY take on the SteelSeries ChatMix dial, for Linux.

![Platform](https://img.shields.io/badge/platform-Linux-informational)
![Audio](https://img.shields.io/badge/audio-PipeWire-blue)
![Firmware](https://img.shields.io/badge/firmware-RP2040-c51a4a)
![Python](https://img.shields.io/badge/python-3.14-3776ab)

<img src="mixy.jpg" alt="Mixy, a small black 3D printed box with a knurled metal dial on top and a USB-C port on the side" width="480">

[Usage](#usage) • [How it works](#how-it-works) • [Build your own](#build-your-own) • [Software setup](#software-setup) • [Troubleshooting](#troubleshooting)

</div>

## Usage

| Dial position | Desktop audio | Chat audio |
| :-- | :-: | :-: |
| All the way left | 100% | Muted |
| Centered | 100% | 100% |
| All the way right | Muted | 100% |

Anything in between fades one side down while the other stays at full volume. You'll hear a pop when the dial reaches the center, so you can find it without looking.

## How it works

```mermaid
flowchart LR
    dial[Mixy dial] -- USB serial --> host[Host software]
    host -- sets volume --> desktop[Mixy Desktop Audio]
    host -- sets volume --> chat[Mixy Chat Audio]
    game([Games, music, browser]) --> desktop
    voice([Voice chat]) --> chat
    desktop --> out[Speakers / headphones]
    chat --> out
```

PipeWire creates two virtual outputs, one for desktop audio and one for chat. The board reads the potentiometer and sends its position over USB, and a small Python service sets the volume of each output to match. It reconnects by itself if you unplug the dial.

## Build your own

### Parts

| Qty | Part | Notes |
| :-: | :-- | :-- |
| 1 | Potentiometer | I used a generic 10k I had lying around |
| 1 | Dial | I got some nice metal ones on AliExpress, but you can 3D print one |
| 1 | USB-C microcontroller | I used a clone of the [Waveshare RP2040-Zero](https://www.waveshare.com/rp2040-zero.htm) |
| 4 | M3x4mm threaded inserts | |
| 4 | M3x5mm screws | I used hex button heads because I think they look nice |
| | Wire and hot glue | |

> [!NOTE]
> If your board isn't RP2040-based, you'll need to modify [`platformio.ini`](firmware/platformio.ini).

### Assembly

1. Print [`mixy-shell.stl`](hardware/mixy-shell.stl) and [`mixy-lid.stl`](hardware/mixy-lid.stl).
2. Add the threaded inserts to the shell.
3. Solder the potentiometer as a voltage divider: outer legs to **3.3V** and **GND**, middle leg to **pin 26**.
4. Fasten the potentiometer to the lid with its nut.
5. Hot glue the board in place with the USB port flush with the shell.
6. Upload the firmware with [PlatformIO](https://platformio.org/):
   ```sh
   cd firmware
   pio run -t upload
   ```
7. Screw on the lid and attach the dial.

## Software setup

Tested on Fedora with PipeWire and Python 3.14.7. These steps assume you clone to `~/mixy`; adjust the paths if you put it somewhere else.

### 1. Install

```sh
git clone https://github.com/adambdia/mixy.git ~/mixy
cd ~/mixy
python3 -m venv .venv
.venv/bin/pip install -r requirements.txt
```

Give yourself access to the serial port:

```sh
sudo usermod -aG dialout $USER
```

### 2. Create the virtual outputs

Find the name of your speakers or headphones:

```sh
pactl list sinks short | grep -v mixy
```

In [`host-software/99-mixy-sinks.conf`](host-software/99-mixy-sinks.conf), set **both** `target.object` lines to that name, then link the file into your PipeWire config:

```sh
mkdir -p ~/.config/pipewire/pipewire.conf.d
ln -sf ~/mixy/host-software/99-mixy-sinks.conf ~/.config/pipewire/pipewire.conf.d/
```

### 3. Create the service

Save this as `~/.config/systemd/user/mixy.service` (`%h` is your home directory):

```ini
[Unit]
Description=Mixy Audio Dial Service
# Wait until PipeWire and the user audio session are fully loaded
After=pipewire.service pipewire-pulse.service wireplumber.service

[Service]
Type=simple
ExecStart=%h/mixy/.venv/bin/python3 %h/mixy/host-software/main.py
Restart=always
RestartSec=5

[Install]
WantedBy=default.target
```

Enable it:

```sh
systemctl --user daemon-reload
systemctl --user enable mixy.service
```

### 4. Route your audio

Reboot so the group change, virtual outputs, and service all take effect. Then use your apps' settings or [pavucontrol](https://flathub.org/en/apps/org.pulseaudio.pavucontrol) to send audio to the right place:

- **Voice chat** to *Mixy Chat Audio*
- **Everything else** to *Mixy Desktop Audio* (easiest to set as your default output)

Plug in the dial and give it a turn. Done!

## Troubleshooting

Start with the logs:

```sh
journalctl --user -u mixy.service -f
```

| Symptom | Things to check |
| :-- | :-- |
| `Mixy not found, trying again...` | The dial is plugged in and flashed with the firmware |
| `Sinks not found, trying again...` | The `.conf` file is linked correctly, and you've logged out or rebooted since |
| Permission denied on the serial port | `groups` lists `dialout`; if not, redo that step and reboot |
| The dial works but there's no sound | Both `target.object` lines match your output device |

## Project layout

```
firmware/        PlatformIO project for the board
hardware/        STLs and FreeCAD source for the case
host-software/   Python service and PipeWire config
```

## License

[MIT](LICENSE)
