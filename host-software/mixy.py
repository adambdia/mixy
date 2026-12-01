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


@contextmanager
def _windows_host(tray):
    from ctypes import Structure, WINFUNCTYPE, WinDLL, WinError, byref, c_ssize_t
    from ctypes import c_size_t, c_ubyte, c_void_p, c_wchar, get_last_error, set_last_error, sizeof
    from ctypes import wintypes as w
    from time import monotonic

    user = WinDLL("user32.dll", use_last_error=True)
    kernel = WinDLL("kernel32.dll", use_last_error=True)
    ptr = c_void_p
    hwnd, uint, text = w.HWND, w.UINT, w.LPCWSTR
    wndproc = WINFUNCTYPE(c_ssize_t, hwnd, uint, w.WPARAM, w.LPARAM)

    def bind(dll, name, result, *types):
        fn = getattr(dll, name)
        fn.restype, fn.argtypes = result, types
        return fn

    class WindowClass(Structure):
        _fields_ = [
            ("style", uint), ("proc", wndproc), ("class_extra", w.INT), ("wnd_extra", w.INT),
            ("instance", ptr), ("icon", ptr), ("cursor", ptr), ("brush", ptr),
            ("menu", text), ("name", text),
        ]

    class TrayIcon(Structure):
        _fields_ = [
            ("size", w.DWORD), ("window", hwnd), ("id", uint), ("flags", uint),
            ("callback", uint), ("icon", ptr), ("tip", c_wchar * 128),
            ("state", w.DWORD), ("state_mask", w.DWORD), ("info", c_wchar * 256),
            ("version", uint), ("info_title", c_wchar * 64), ("info_flags", w.DWORD),
            ("guid", c_ubyte * 16), ("balloon_icon", ptr),
        ]

    default_proc = bind(user, "DefWindowProcW", c_ssize_t, hwnd, uint, w.WPARAM, w.LPARAM)
    module = bind(kernel, "GetModuleHandleW", ptr, text)(None)
    close_handle = bind(kernel, "CloseHandle", w.BOOL, ptr)
    create_mutex = bind(kernel, "CreateMutexW", ptr, ptr, w.BOOL, text)
    register = bind(user, "RegisterClassW", w.WORD, ptr)
    unregister = bind(user, "UnregisterClassW", w.BOOL, text, ptr)
    create_window = bind(
        user, "CreateWindowExW", hwnd,
        w.DWORD, text, text, w.DWORD, w.INT, w.INT, w.INT, w.INT, hwnd, ptr, ptr, ptr,
    )
    destroy_window = bind(user, "DestroyWindow", w.BOOL, hwnd)
    peek = bind(user, "PeekMessageW", w.BOOL, ptr, hwnd, uint, uint, uint)
    dispatch = bind(user, "DispatchMessageW", c_ssize_t, ptr)
    wait_for_message = bind(
        user, "MsgWaitForMultipleObjects", w.DWORD, w.DWORD, ptr, w.BOOL, w.DWORD, w.DWORD,
    )
    running = True
    ports_changed = False
    msg = w.MSG()
    icon = TrayIcon(size=sizeof(TrayIcon), id=1, flags=0x87, callback=0x8001, version=4)
    icon.tip = "Mixy: waiting for dial"
    taskbar_created = 0

    if tray:
        notify = bind(WinDLL("shell32.dll"), "Shell_NotifyIconW", w.BOOL, w.DWORD, ptr)
        taskbar_created = bind(user, "RegisterWindowMessageW", uint, text)("TaskbarCreated")
        icon.icon = bind(user, "LoadIconW", ptr, ptr, ptr)(None, 32512)  # IDI_APPLICATION
        create_menu = bind(user, "CreatePopupMenu", ptr)
        append_menu = bind(user, "AppendMenuW", w.BOOL, ptr, uint, c_size_t, text)
        destroy_menu = bind(user, "DestroyMenu", w.BOOL, ptr)
        foreground = bind(user, "SetForegroundWindow", w.BOOL, hwnd)
        cursor = bind(user, "GetCursorPos", w.BOOL, ptr)
        track_menu = bind(
            user, "TrackPopupMenu", w.BOOL, ptr, uint, w.INT, w.INT, w.INT, hwnd, ptr,
        )
        post = bind(user, "PostMessageW", w.BOOL, hwnd, uint, w.WPARAM, w.LPARAM)

    def add_icon():
        if notify(0, byref(icon)):  # NIM_ADD; Explorer may still be starting at sign-in.
            notify(4, byref(icon))  # NIM_SETVERSION

    @wndproc
    def on_message(window, message, wp, lp):
        nonlocal running, ports_changed
        if message == 0x10 or (message == 0x16 and wp):  # WM_CLOSE / WM_ENDSESSION
            running = False
            return 0
        if message == 0x219:  # WM_DEVICECHANGE; serial port changes are broadcast.
            ports_changed = True
            return 1
        if tray and icon.window and message == taskbar_created:
            add_icon()
            return 0
        if tray and message == icon.callback and (lp & 0xFFFF) in (0x7B, 0x401):
            # WM_CONTEXTMENU or NIN_KEYSELECT.
            menu = create_menu()
            if menu:
                point = w.POINT()
                cursor(byref(point))
                append_menu(menu, 0, 1, "Quit Mixy")
                foreground(window)
                if track_menu(menu, 0x182, point.x, point.y, 0, window, None) == 1:
                    running = False
                post(window, 0, 0, 0)  # Let the next tray menu take focus.
                destroy_menu(menu)
            return 0
        return default_proc(window, message, wp, lp)

    def wait(seconds=0):
        nonlocal ports_changed
        deadline = monotonic() + seconds
        while running:
            while running and peek(byref(msg), None, 0, 0, 1):  # PM_REMOVE
                dispatch(byref(msg))
            remaining = deadline - monotonic()
            if not running or ports_changed or remaining <= 0:
                ports_changed = False
                break
            wait_for_message(0, None, False, max(1, int(remaining * 1000)), 0x4FF)
        return running

    def set_status(connected):
        if tray:
            icon.tip = "Mixy: dial connected" if connected else "Mixy: waiting for dial"
            notify(1, byref(icon))  # NIM_MODIFY

    with ExitStack() as refs:
        set_last_error(0)
        mutex = create_mutex(None, False, r"Local\Mixy.AudioDial")
        if not mutex:
            raise WinError(get_last_error())
        refs.callback(close_handle, mutex)
        if get_last_error() == 183:  # ERROR_ALREADY_EXISTS
            raise OSError("Mixy is already running. Quit the other copy before starting this one.")
        cls = WindowClass(proc=on_message, instance=module, name="Mixy.AudioDial")
        if not register(byref(cls)):
            raise WinError(get_last_error())
        refs.callback(unregister, cls.name, module)
        window = create_window(0, cls.name, "Mixy", 0, 0, 0, 0, 0, None, None, module, None)
        if not window:
            raise WinError(get_last_error())
        refs.callback(destroy_window, window)
        if tray:
            icon.window = window
            add_icon()
            refs.callback(notify, 2, byref(icon))  # NIM_DELETE
        yield wait, set_status


def _windows_dial(port, wait):
    from ctypes import WinDLL, byref, c_ulong, c_void_p, c_wchar_p
    from ctypes import create_unicode_buffer, sizeof
    from time import monotonic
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

    while wait():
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
            attached = False
            try:
                with serial.Serial(device, baudrate=9600, timeout=0.1) as ser:
                    ser.reset_input_buffer()
                    print(f"Reading Mixy on {device}.", flush=True)
                    deadline = monotonic() + 1
                    while wait():
                        raw = ser.readline()
                        if raw.endswith(b"\n"):
                            try:
                                dial = int(raw)
                            except ValueError:
                                pass
                            else:
                                attached = True
                                deadline = monotonic() + 1
                                yield dial
                                continue
                        if monotonic() >= deadline:
                            raise serial.SerialException("no dial data")
                    return
            except serial.SerialException as exc:
                print(f"Mixy serial error on {device} ({exc}), retrying...", flush=True)
                if attached:
                    yield None
                    continue
        if not wait(GET_MIXY_PORT_DELAY):
            return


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
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--background", action="store_true", help="Show Mixy in the notification area")
    mode.add_argument("--enable-startup", action="store_true", help="Start Mixy now and at sign-in")
    mode.add_argument("--disable-startup", action="store_true", help="Remove Mixy from Startup apps")
    args = parser.parse_args()
    chat_apps = {name.casefold().removesuffix(".exe") for name in args.chat_app or ["Discord"]}

    centered = False
    pop_file = str(POP_SOUND)
    pop_flags = winsound.SND_FILENAME | winsound.SND_ASYNC | winsound.SND_NODEFAULT
    try:
        if args.enable_startup or args.disable_startup:
            from subprocess import Popen, list2cmdline
            import winreg

            run_key = r"Software\Microsoft\Windows\CurrentVersion\Run"
            if args.disable_startup:
                try:
                    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, run_key, 0,
                                        winreg.KEY_SET_VALUE) as key:
                        winreg.DeleteValue(key, "Mixy")
                except FileNotFoundError:
                    pass
                print("Mixy will no longer start at sign-in. Use Quit Mixy to stop it now.")
                return
            pythonw = Path(sys.executable).with_name("pythonw.exe")
            if not pythonw.is_file():
                raise OSError(f"Can't find the windowless Python launcher at {pythonw}.")
            command = [str(pythonw), str(BASEDIR / "main.py"), "--background"]
            if args.port:
                command.extend(("--port", args.port))
            for app in args.chat_app or ():
                command.extend(("--chat-app", app))
            value = list2cmdline(command)
            if len(value.encode("utf-16-le")) // 2 > 260:
                raise OSError("Move Mixy to a shorter path or use fewer startup arguments.")
            with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, run_key, 0,
                                    winreg.KEY_SET_VALUE) as key:
                winreg.SetValueEx(key, "Mixy", 0, winreg.REG_SZ, value)
            Popen(command)
            print("Mixy starts at sign-in. Look for the Mixy icon in the notification area.")
            return

        with _windows_host(args.background) as (wait, set_status), ExitStack() as mixer:
            update = None
            with closing(_windows_dial(args.port, wait)) as readings:
                for dial in readings:
                    if dial is None:
                        mixer.close()
                        set_status(False)
                        update = None
                        centered = False
                        continue
                    if update is None:
                        update = mixer.enter_context(_windows_mixer(chat_apps))
                        set_status(True)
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
        print(f"Mixy: {exc}", file=sys.stderr, flush=True)
        return 1
