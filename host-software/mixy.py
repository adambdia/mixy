import sys
from contextlib import ExitStack, closing, contextmanager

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


@contextmanager
def _windows_mixer(chat_apps):
    from ctypes import POINTER, WINFUNCTYPE, WinDLL, WinError, byref, cast
    from ctypes import c_float, c_long, c_ulong, c_void_p, c_wchar_p
    from ctypes import create_unicode_buffer, wstring_at
    from os import getpid
    from time import monotonic
    from uuid import UUID

    ole = WinDLL("ole32.dll")
    ole.CoInitializeEx.argtypes = [c_void_p, c_ulong]
    ole.CoCreateInstance.argtypes = [c_void_p, c_void_p, c_ulong, c_void_p, c_void_p]
    ole.CoTaskMemFree.argtypes = [c_void_p]
    ole.CoTaskMemFree.restype = ole.CoUninitialize.restype = None

    kernel = WinDLL("kernel32.dll")
    kernel.OpenProcess.argtypes = [c_ulong, c_long, c_ulong]
    kernel.OpenProcess.restype = c_void_p
    kernel.QueryFullProcessImageNameW.argtypes = [c_void_p, c_ulong, c_wchar_p, c_void_p]
    kernel.CloseHandle.argtypes = [c_void_p]

    clsid = UUID("bcde0395-e52f-467c-8e3d-c4579291692e").bytes_le  # MMDeviceEnumerator
    enumerator_iid = UUID("a95664d2-9614-4f35-a746-de8db63617e6").bytes_le
    manager_iid = UUID("77aa99a0-1bd6-484f-8bc7-2c654c9a9b6f").bytes_le
    session_iid = UUID("bfb7ff88-7239-4fc9-8fa2-07c950be9c6d").bytes_le
    volume_iid = UUID("87ce5498-68d6-44e5-9215-6da47ef883d8").bytes_le
    vtable = POINTER(POINTER(c_void_p))

    def check(status):
        if status < 0:
            raise WinError(status)

    def method(pointer, slot, *types, result=c_long):
        return WINFUNCTYPE(result, c_void_p, *types)(cast(pointer, vtable)[0][slot])

    def out(pointer, slot, types=(), args=(), result=c_void_p):
        value = result()
        check(method(pointer, slot, *types, c_void_p)(pointer, *args, byref(value)))
        return value.value

    def release(pointer):
        method(pointer, 2, result=c_ulong)(pointer)

    def acquire(stack, pointer, *signature):
        ref = out(pointer, *signature)
        stack.callback(release, ref)
        return ref

    @contextmanager
    def connected():
        try:
            yield
        except OSError as exc:
            # AUDCLNT_E_DEVICE_INVALIDATED or HRESULT_FROM_WIN32(ERROR_NOT_FOUND).
            if exc.winerror & 0xFFFFFFFF not in (0x88890004, 0x80070490):
                raise

    def set_level(pointer, level):
        check(method(pointer, 3, c_float, c_void_p)(pointer, level, None))

    def restore(entry):
        pointer, _, baseline, last = entry
        try:
            with connected():
                if baseline != last and out(pointer, 4, result=c_float) == last:
                    set_level(pointer, baseline)
        finally:
            release(pointer)

    sessions = {}
    own_pid = getpid()
    image = create_unicode_buffer(32768)
    length = c_ulong()
    refresh_at = 0
    previous = None

    def playback_sessions():
        with ExitStack() as refs:
            # EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE).
            devices = acquire(refs, enumerator, 3, (c_long, c_ulong), (0, 1))
            for index in range(out(devices, 3, result=c_ulong)):
                with connected():
                    device = acquire(refs, devices, 4, (c_ulong,), (index,))
                    # Activate(IAudioSessionManager2, CLSCTX_ALL, NULL).
                    types = (c_void_p, c_ulong, c_void_p)
                    manager = acquire(refs, device, 3, types, (manager_iid, 23, None))
                    listing = acquire(refs, manager, 5)
                    for i in range(out(listing, 3, result=c_long)):
                        with connected():
                            control = acquire(refs, listing, 4, (c_long,), (i,))
                            session = acquire(refs, control, 0, (c_void_p,), (session_iid,))
                            if out(session, 3, result=c_long) != 2:  # Expired
                                yield session

    def update(volume):
        nonlocal refresh_at, previous
        now = monotonic()
        changed = volume != previous
        if now >= refresh_at:
            refresh_at = now + 0.25
            missing = set(sessions)
            with closing(playback_sessions()) as playback:
                for session in playback:
                    with connected():
                        label = out(session, 13)
                        try:
                            identifier = wstring_at(label)
                        finally:
                            ole.CoTaskMemFree(label)
                        if identifier in sessions:
                            missing.discard(identifier)
                            continue
                        pid = out(session, 14, result=c_ulong)
                        if pid == own_pid:  # Don't attenuate Mixy's center cue.
                            continue
                        chat = False
                        process = kernel.OpenProcess(0x1000, 0, pid) if pid else None
                        if process:
                            try:
                                length.value = len(image)
                                if kernel.QueryFullProcessImageNameW(
                                    process, 0, image, byref(length),
                                ):
                                    name = Path(image.value).name.casefold()
                                    chat = name.removesuffix(".exe") in chat_apps
                            finally:
                                kernel.CloseHandle(process)
                        pointer = out(session, 0, (c_void_p,), (volume_iid,))
                        sessions[identifier] = (pointer, chat, None, None)
            for identifier in missing:
                restore(sessions.pop(identifier))
        elif not changed:
            return False

        previous = volume
        gains = (volume[0] ** 3, volume[1] ** 3)  # Match the PulseAudio volume curve.
        for identifier, (pointer, chat, baseline, last) in sessions.items():
            with connected():
                level = out(pointer, 4, result=c_float)
                if level != last:  # First scan or a manual Volume Mixer adjustment.
                    baseline = level
                target = c_float(baseline * gains[chat]).value
                if target != last or level != last:
                    sessions[identifier] = (pointer, chat, baseline, target)
                if target != level:
                    set_level(pointer, target)
        return changed

    with ExitStack() as refs:
        check(ole.CoInitializeEx(None, 0))  # COINIT_MULTITHREADED
        refs.callback(ole.CoUninitialize)
        pointer = c_void_p()
        check(ole.CoCreateInstance(clsid, None, 23, enumerator_iid, byref(pointer)))
        enumerator = pointer.value
        refs.callback(release, enumerator)
        try:
            yield update
        finally:
            for entry in sessions.values():
                refs.callback(restore, entry)


def windows_main():
    import argparse
    import winsound

    parser = argparse.ArgumentParser(description="Mix game and chat audio with your Mixy dial.")
    parser.add_argument("--port", help="Override serial port autodetection (e.g. COM4)")
    parser.add_argument(
        "--chat-app", action="append", metavar="EXE",
        help="Chat executable name; repeat for multiple apps (default: Discord.exe)",
    )
    args = parser.parse_args()
    chat_apps = {name.casefold().removesuffix(".exe") for name in args.chat_app or ["Discord"]}

    centered = False
    pop_file = str(POP_SOUND)
    pop_flags = winsound.SND_FILENAME | winsound.SND_ASYNC | winsound.SND_NODEFAULT
    try:
        with _windows_mixer(chat_apps) as update, closing(_windows_dial(args.port)) as readings:
            for dial in readings:
                volume = volume_from_dial(dial)
                if update(volume):
                    print(f"Setting volume: {volume[0]}, {volume[1]}", flush=True)

                in_center = dial_in_deadzone(dial)
                if in_center and not centered:
                    winsound.PlaySound(pop_file, pop_flags)
                centered = in_center
    except KeyboardInterrupt:
        print("Terminating.", flush=True)
    except OSError as exc:
        parser.exit(1, f"Mixy: {exc}\n")
