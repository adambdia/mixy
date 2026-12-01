import sys

import serial
import serial.tools.list_ports
from time import sleep
from pathlib import Path

if sys.platform != "win32":
    import pulsectl
    from playsound3 import playsound

GET_MIXY_PORT_DELAY = 5
GET_SINKS_DELAY = 5

last_data = 0

BASEDIR = Path(__file__).resolve().parent
POP_SOUND = BASEDIR / "pop.wav"
POP_DEADZONE = 5
in_deadzone = False


def dial_in_deadzone(dial):
    if (50 - POP_DEADZONE) < dial and dial < (50 + POP_DEADZONE):
        return True
    else:
        return False


def volume_from_dial(dial):
    desktop = 0
    chat = 0
    if dial > 50:
        chat = 100
        desktop = 100 - (dial - 50) * 2
    else:
        desktop = 100
        chat = (dial + 50) * 2 - 100

    # clamp values
    desktop = max(0.0, min(1.0, desktop / 100.0))
    chat = max(0.0, min(1.0, chat / 100.0))

    return desktop, chat


def set_volume(pulse, desktop_sink, chat_sink, desktop_vol, chat_vol):
    pulse.volume_set_all_chans(desktop_sink, desktop_vol)
    pulse.volume_set_all_chans(chat_sink, chat_vol)


def get_sinks(pulse):
    try:
        sinks = pulse.sink_list()
        desktop_sink = next((s for s in sinks if s.name == "mixy_desktop_sink"), None)
        chat_sink = next((s for s in sinks if s.name == "mixy_chat_sink"), None)
        return desktop_sink, chat_sink
    except Exception:
        return None, None


def pulse_init():
    pulse = pulsectl.Pulse("mixy")
    print("Getting sinks...", flush=True)
    desktop_sink, chat_sink = get_sinks(pulse)
    while desktop_sink is None or chat_sink is None:
        print("Sinks not found, trying again...", flush=True)
        desktop_sink, chat_sink = get_sinks(pulse)
        sleep(GET_SINKS_DELAY)
    print("Sinks found.", flush=True)
    return pulse, desktop_sink, chat_sink


def get_mixy_port():
    ports = serial.tools.list_ports.comports()
    for port in ports:
        if "mixy Audio Dial" in port.description:
            mixy_port = port.device
            print(port, flush=True)
            return mixy_port
    return None


def open_device():
    ser = None
    # keep looking for mixy port
    mixy_port = get_mixy_port()
    while mixy_port is None:
        print("Mixy not found, trying again...", flush=True)
        mixy_port = get_mixy_port()
        sleep(GET_MIXY_PORT_DELAY)

    print("Opening serial port...", flush=True)
    ser = serial.Serial(mixy_port, baudrate=9600, timeout=1)
    sleep(1)
    ser.reset_input_buffer()
    print("Port opened.", flush=True)
    return ser


def play_pop():
    playsound(POP_SOUND, block=False)


def _windows_dial(port):
    from ctypes import WinDLL, byref, c_ulong, c_void_p, c_wchar_p
    from ctypes import create_unicode_buffer, sizeof
    from uuid import UUID

    cfgmgr = WinDLL("cfgmgr32.dll")
    cfgmgr.CM_Locate_DevNodeW.argtypes = [c_void_p, c_wchar_p, c_ulong]
    cfgmgr.CM_Get_DevNode_PropertyW.argtypes = [
        c_ulong, c_void_p, c_void_p, c_void_p, c_void_p, c_ulong,
    ]
    # DEVPKEY_Device_BusReportedDeviceDesc: GUID followed by property ID 4.
    description_key = UUID("540b947e-8b40-45bc-a8a2-6a0b894cbda2").bytes_le + b"\x04\0\0\0"
    node, prop_type = c_ulong(), c_ulong()
    description = create_unicode_buffer(256)
    size = c_ulong()

    while True:
        device = port
        if device is None:
            for info in serial.tools.list_ports.comports():
                if "mixy Audio Dial" in info.description:
                    device = info.device
                    break
                if info.vid is None or info.pid is None or not info.serial_number:
                    continue
                # usbser exposes the interface name, not the USB parent's product name.
                instance = f"USB\\VID_{info.vid:04X}&PID_{info.pid:04X}\\{info.serial_number}"
                if cfgmgr.CM_Locate_DevNodeW(byref(node), instance, 0) != 0:
                    continue
                size.value = sizeof(description)
                status = cfgmgr.CM_Get_DevNode_PropertyW(
                    node, description_key, byref(prop_type), description, byref(size), 0,
                )
                if status == 0 and description.value == "mixy Audio Dial":
                    device = info.device
                    break

        if device is None:
            print("Mixy not found, trying again...", flush=True)
        else:
            try:
                with serial.Serial(device, baudrate=9600, timeout=1) as ser:
                    sleep(1)
                    ser.reset_input_buffer()
                    print(f"Reading Mixy on {device}.", flush=True)
                    while True:
                        raw = ser.readline()
                        if not raw.endswith(b"\n"):
                            continue
                        try:
                            dial = int(raw)
                        except ValueError:
                            continue
                        yield dial
            except serial.SerialException as exc:
                print(f"Mixy serial error on {device} ({exc}), retrying...", flush=True)
        sleep(GET_MIXY_PORT_DELAY)


def windows_main():
    import argparse
    from contextlib import closing
    from ctypes import WinDLL, byref, c_char_p, c_long, c_void_p, sizeof
    from math import log10
    import winreg
    import winsound

    parser = argparse.ArgumentParser(description="Mix game and chat audio with your Mixy dial.")
    parser.add_argument("--port", help="Override serial port autodetection (e.g. COM4)")
    args = parser.parse_args()
    uninstall_key = (
        r"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall"
        r"\VB:Voicemeeter {17359A74-1236-5467}"
    )
    dll = "VoicemeeterRemote64.dll" if sizeof(c_void_p) == 8 else "VoicemeeterRemote.dll"
    try:
        with winreg.OpenKey(
            winreg.HKEY_LOCAL_MACHINE, uninstall_key, 0,
            winreg.KEY_READ | winreg.KEY_WOW64_32KEY,
        ) as key:
            uninstall, _ = winreg.QueryValueEx(key, "UninstallString")
        api = WinDLL(str(Path(uninstall.strip('"')).with_name(dll)))
    except OSError as exc:
        parser.exit(1, f"Mixy: Install Voicemeeter Banana before starting Mixy ({exc}).\n")

    api.VBVMR_SetParameters.argtypes = [c_char_p]
    api.VBVMR_GetVoicemeeterType.argtypes = [c_void_p]
    status = api.VBVMR_Login()
    if status < 0:
        parser.exit(1, f"Mixy: Voicemeeter login failed ({status}).\n")
    if status == 1:
        print("Waiting for Voicemeeter Banana...", flush=True)

    previous = None
    centered = False
    edition = c_long()
    pop_file = str(POP_SOUND)
    pop_flags = winsound.SND_FILENAME | winsound.SND_ASYNC | winsound.SND_NODEFAULT
    try:
        with closing(_windows_dial(args.port)) as readings:
            for dial in readings:
                if api.VBVMR_IsParametersDirty() < 0:
                    if previous is not None:
                        print("Waiting for Voicemeeter Banana...", flush=True)
                    previous = None
                    continue
                if previous is None:
                    if api.VBVMR_GetVoicemeeterType(byref(edition)) != 0:
                        continue
                    if edition.value != 2:
                        parser.exit(1, "Mixy: Run Voicemeeter Banana, not another edition.\n")

                volume = volume_from_dial(dial)
                if volume != previous:
                    script = ""
                    for strip, level in enumerate(volume, start=3):
                        # Match the PulseAudio curve, down to Voicemeeter's -60 dB floor.
                        gain = max(-60, 60 * log10(level)) if level else -60
                        script += f"Strip[{strip}].Gain={gain:.2f};"
                        script += f"Strip[{strip}].Mute={int(not level)};"
                    status = api.VBVMR_SetParameters(script.encode("ascii"))
                    if status == -2:
                        previous = None
                        print("Waiting for Voicemeeter Banana...", flush=True)
                        continue
                    if status != 0:
                        parser.exit(1, f"Mixy: Voicemeeter volume update failed ({status}).\n")
                    print(f"Setting volume: {volume[0]}, {volume[1]}", flush=True)
                    previous = volume

                in_center = dial_in_deadzone(dial)
                if in_center and not centered:
                    winsound.PlaySound(pop_file, pop_flags)
                centered = in_center
    except KeyboardInterrupt:
        print("Terminating.", flush=True)
    finally:
        api.VBVMR_Logout()
