#include "platform.h"

#include <dbt.h>
#include <imm.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

enum {
    COMMAND_CAPACITY = 32767,
    INPUT_TIMEOUT_MS = 1000,
    RETRY_MS = 5000,
    STARTUP_LIMIT = 260,
};

static const wchar_t mutex_name[] = L"Local\\Mixy.AudioDial";
static const wchar_t window_class[] = L"Mixy.AudioDial.NativeControl";
static const wchar_t run_key[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

typedef enum {
    FOREGROUND, HELP, BACKGROUND, ENABLE_STARTUP, DISABLE_STARTUP, QUIT,
} Mode;

typedef struct {
    Mode mode;
    const wchar_t *port;
    wchar_t **chat_apps;
    int chat_count;
} Options;

static void win_error_text(DWORD code, wchar_t text[256])
{
    DWORD length = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM |
        FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code, 0, text, 256, NULL);
    if (!length) {
        swprintf(text, 256, L"error 0x%08lX", (unsigned long)code);
    } else {
        while (length && (text[length - 1] == L'\n' || text[length - 1] == L'\r')) {
            text[--length] = L'\0';
        }
    }
}

static int report_error(const wchar_t *action, DWORD code)
{
    wchar_t text[256];
    win_error_text(code, text);
    fwprintf(stderr, L"Mixy: %ls: %ls\n", action, text);
    return 1;
}

static DWORD sibling_path(wchar_t *path, DWORD capacity, const wchar_t *name)
{
    DWORD size = GetModuleFileNameW(NULL, path, capacity);
    if (!size) {
        return GetLastError();
    }
    if (size == capacity) {
        return ERROR_FILENAME_EXCED_RANGE;
    }
    wchar_t *leaf = wcsrchr(path, L'\\');
    leaf = leaf ? leaf + 1 : path;
    size_t length = wcslen(name) + 1;
    if (length > capacity - (size_t)(leaf - path)) {
        return ERROR_FILENAME_EXCED_RANGE;
    }
    wmemcpy(leaf, name, length);
    return ERROR_SUCCESS;
}

static DWORD launch_child(const wchar_t *path, wchar_t *command, PROCESS_INFORMATION *child)
{
    STARTUPINFOW startup = {.cb = sizeof(startup)};
    if (!CreateProcessW(path, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup, child)) {
        return GetLastError();
    }
    CloseHandle(child->hThread);
    return ERROR_SUCCESS;
}

#if defined(MIXY_BACKGROUND)
// Run the cue in a short-lived process so WinMM doesn't warm up a parked host.
static int render_center_cue(void)
{
    wchar_t path[PATH_CAPACITY];
    if (sibling_path(path, PATH_CAPACITY, L"pop.wav")) {
        return 1;
    }
    HMODULE winmm = LoadLibraryExW(L"winmm.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!winmm) {
        return 1;
    }
    typedef BOOL (WINAPI *PlaySoundProc)(LPCWSTR, HMODULE, DWORD);
    FARPROC proc = GetProcAddress(winmm, "PlaySoundW");
    PlaySoundProc play = (PlaySoundProc)(void (*)(void))proc;
    return !play || !play(path, NULL, SND_FILENAME | SND_SYNC | SND_NODEFAULT);
}
#endif

static void play_center(HANDLE *process, DWORD *pid)
{
    if (*process) {
        if (WaitForSingleObject(*process, 0) == WAIT_TIMEOUT) {
            return;
        }
        CloseHandle(*process);
        *process = NULL;
        *pid = 0;
    }
    wchar_t short_path[MAX_PATH];
    wchar_t *path = short_path;
    DWORD error = sibling_path(path, MAX_PATH, L"mixyd.exe");
    if (error == ERROR_FILENAME_EXCED_RANGE) {
        path = malloc(PATH_CAPACITY * sizeof(*path));
        if (path) {
            error = sibling_path(path, PATH_CAPACITY, L"mixyd.exe");
        }
    }
    wchar_t command[] = L"mixyd.exe --center-cue";
    PROCESS_INFORMATION child;
    if (!error && !launch_child(path, command, &child)) {
        *process = child.hProcess;
        *pid = child.dwProcessId;
    }
    if (path != short_path) {
        free(path);
    }
}

static DWORD console_thread;

static BOOL WINAPI console_control(DWORD event)
{
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT) {
        return PostThreadMessageW(console_thread, WM_QUIT, 0, 0);
    }
    return FALSE;
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wp, LPARAM lp)
{
    if (message == WM_NCCREATE) {
        const CREATESTRUCTW *creation = (const CREATESTRUCTW *)lp;
        SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)creation->lpCreateParams);
        return TRUE;
    }
    Host *host = (Host *)GetWindowLongPtrW(window, GWLP_USERDATA);
    if (message == WM_CLOSE || (message == WM_ENDSESSION && wp)) {
        host->stopping = true;
        return 0;
    }
    if (message == WM_DEVICECHANGE && (wp == DBT_DEVICEARRIVAL ||
        wp == DBT_DEVICEREMOVECOMPLETE || wp == DBT_DEVNODES_CHANGED)) {
        host->ports_changed = true;
        return TRUE;
    }
    return DefWindowProcW(window, message, wp, lp);
}

static bool pump_messages(Host *host)
{
    MSG message;
    while (!host->stopping && PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
        if (message.message == WM_QUIT) {
            host->stopping = true;
            if (host->log) {
                wprintf(L"Terminating.\n");
            }
            break;
        }
        DispatchMessageW(&message);
    }
    return !host->stopping;
}

DWORD host_wait(Host *host, HANDLE ready, ULONGLONG deadline)
{
    DWORD count = ready != NULL;
    while (pump_messages(host)) {
        // A device change shortens a reconnect delay, not an in-flight read.
        if (!ready && host->ports_changed) {
            break;
        }
        ULONGLONG now = GetTickCount64();
        DWORD delay = deadline > now ? (DWORD)(deadline - now) : 0;
        DWORD result = MsgWaitForMultipleObjectsEx(count, ready ? &ready : NULL, delay,
            QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (result != WAIT_OBJECT_0 + count) {
            return result;
        }
    }
    return WAIT_TIMEOUT;
}

static int read_dial(Host *host, const Options *options)
{
    HRESULT status = S_OK;
    HANDLE cue = NULL;
    Serial serial;
    DWORD init_error = serial_init(&serial);
    if (init_error) {
        return report_error(L"Can't create serial I/O event", init_error);
    }
    Mixer mixer;
    mixer_init(&mixer, options->chat_apps, options->chat_count);
    while (pump_messages(host)) {
        host->ports_changed = false;
        wchar_t found[PORT_CAPACITY];
        const wchar_t *port = options->port;
        if (!port && serial_find_port(found)) {
            port = found;
        }
        if (!port) {
            if (host->log) {
                wprintf(L"Mixy not found, trying again...\n");
                fflush(stdout);
            }
            host_wait(host, NULL, GetTickCount64() + RETRY_MS);
            continue;
        }
        DWORD error = serial_open(&serial, port);
        bool received_sample = false;
        if (!error) {
            if (host->log) {
                wprintf(L"Reading Mixy on %ls.\n", port);
                fflush(stdout);
            }
            DialReader reader = {0};
            ULONGLONG input_deadline = GetTickCount64() + INPUT_TIMEOUT_MS;
            while (pump_messages(host)) {
                char bytes[128];
                DWORD size;
                error = serial_receive(&serial, host, input_deadline, bytes, sizeof(bytes), &size);
                if (error) {
                    break;
                }
                for (DWORD i = 0; i < size; i++) {
                    DialSample sample;
                    if (!dial_feed(&reader, bytes[i], &sample)) {
                        continue;
                    }
                    received_sample = true;
                    ULONGLONG now = GetTickCount64();
                    input_deadline = now + INPUT_TIMEOUT_MS;
                    status = mixer_update(&mixer, &sample, now);
                    if (FAILED(status)) {
                        break;
                    }
                    if (sample.entered_center) {
                        play_center(&cue, &mixer.cue_pid);
                    }
                }
                if (FAILED(status)) {
                    break;
                }
                // Continuous garbage can wake the port without resetting the watchdog.
                if (GetTickCount64() >= input_deadline) {
                    error = ERROR_TIMEOUT;
                    break;
                }
            }
            serial_close(&serial);
        }
        if (error && !host->stopping && host->log) {
            wchar_t text[256] = L"no dial data";
            if (error != ERROR_TIMEOUT) {
                win_error_text(error, text);
            }
            wprintf(L"Mixy serial error on %ls (%ls), retrying...\n", port, text);
            fflush(stdout);
        }
        if (FAILED(status) || host->stopping) {
            break;
        }
        if (received_sample) {
            status = mixer_reset(&mixer);
            if (FAILED(status)) {
                break;
            }
        } else {
            host_wait(host, NULL, GetTickCount64() + RETRY_MS);
        }
    }
    serial_destroy(&serial);
    HRESULT restored = mixer_reset(&mixer);
    if (cue) {
        if (WaitForSingleObject(cue, 0) == WAIT_TIMEOUT) {
            TerminateProcess(cue, 0); // Only this host's short-lived playback helper.
        }
        CloseHandle(cue);
    }
    if (FAILED(status)) {
        return report_error(L"Can't mix Windows audio", status);
    }
    if (FAILED(restored)) {
        return report_error(L"Can't restore Windows audio", restored);
    }
    return 0;
}

static int run_host(HINSTANCE instance, const Options *options, bool gui)
{
    SetLastError(ERROR_SUCCESS);
    HANDLE mutex = CreateMutexW(NULL, FALSE, mutex_name);
    DWORD error = GetLastError();
    if (!mutex) {
        return report_error(L"Can't create host mutex", error);
    }
    if (error == ERROR_ALREADY_EXISTS) {
        fwprintf(stderr, L"Mixy is already running. Use --quit to stop it first.\n");
        CloseHandle(mutex);
        return 1;
    }
    // This window only receives control messages; it never takes text input.
    ImmDisableIME((DWORD)-1);
    WNDCLASSW cls = {
        .lpfnWndProc = window_proc, .hInstance = instance, .lpszClassName = window_class,
    };
    if (!RegisterClassW(&cls)) {
        error = GetLastError();
        CloseHandle(mutex);
        return report_error(L"Can't register control window", error);
    }
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    Host host = {.log = output && output != INVALID_HANDLE_VALUE};
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        window_class, L"Mixy.AudioDial", WS_POPUP, 0, 0, 0, 0, NULL, NULL, instance, &host);
    int result;
    if (!window) {
        result = report_error(L"Can't create control window", GetLastError());
    } else {
        console_thread = GetCurrentThreadId();
        if (!gui && !SetConsoleCtrlHandler(console_control, TRUE)) {
            result = report_error(L"Can't register Ctrl+C handler", GetLastError());
        } else {
            result = read_dial(&host, options);
            if (!gui) {
                SetConsoleCtrlHandler(console_control, FALSE);
            }
        }
        DestroyWindow(window);
    }
    UnregisterClassW(window_class, instance);
    CloseHandle(mutex);
    return result;
}

static bool append_argument(wchar_t *command, size_t *used, const wchar_t *prefix,
    const wchar_t *argument)
{
    size_t n = *used;
    size_t length = wcslen(prefix);
    if (n + length + 3 >= COMMAND_CAPACITY) {
        return false;
    }
    if (n) {
        command[n++] = L' ';
    }
    wmemcpy(command + n, prefix, length);
    n += length;
    command[n++] = L'"';
    for (;;) {
        const wchar_t *start = argument;
        while (*argument == L'\\') {
            argument++;
        }
        // Before a closing quote or literal quote, the CRT pairs backslashes.
        size_t slashes = (size_t)(argument - start);
        if (!*argument || *argument == L'"') {
            slashes = slashes * 2 + (*argument == L'"');
        }
        if (n + slashes + 1 >= COMMAND_CAPACITY) {
            return false;
        }
        if (slashes) {
            wmemset(command + n, L'\\', slashes);
            n += slashes;
        }
        if (!*argument) {
            break;
        }
        command[n++] = *argument++;
    }
    command[n++] = L'"';
    command[n] = L'\0';
    *used = n;
    return true;
}

static DWORD configure_startup(const wchar_t *command, size_t length)
{
    HKEY key;
    LSTATUS status;
    if (command) {
        status = RegCreateKeyExW(HKEY_CURRENT_USER, run_key, 0, NULL, 0,
            KEY_SET_VALUE, NULL, &key, NULL);
    } else {
        status = RegOpenKeyExW(HKEY_CURRENT_USER, run_key, 0, KEY_SET_VALUE, &key);
    }
    if (status == ERROR_SUCCESS) {
        if (command) {
            status = RegSetValueExW(key, L"Mixy", 0, REG_SZ, (const BYTE *)command,
                (DWORD)((length + 1) * sizeof(*command)));
        } else {
            status = RegDeleteValueW(key, L"Mixy");
        }
        RegCloseKey(key);
    }
    return !command && status == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : status;
}

static int launch_background(const Options *options)
{
    wchar_t executable[PATH_CAPACITY];
    DWORD error = sibling_path(executable, PATH_CAPACITY, L"mixyd.exe");
    if (error) {
        return report_error(L"Can't locate mixyd.exe", error);
    }
    wchar_t command[COMMAND_CAPACITY];
    size_t length = 0;
    bool fits = append_argument(command, &length, L"", executable);
    if (fits && options->port) {
        fits = append_argument(command, &length, L"--port=", options->port);
    }
    for (int i = 0; fits && i < options->chat_count; i++) {
        fits = append_argument(command, &length, L"--chat-app=", options->chat_apps[i]);
    }
    bool startup = options->mode == ENABLE_STARTUP;
    if (startup && (!fits || length > STARTUP_LIMIT)) {
        fwprintf(stderr, L"Mixy: Move Mixy to a shorter path or use fewer startup arguments.\n");
        return 1;
    }
    if (!fits) {
        return report_error(L"Can't launch mixyd.exe", ERROR_FILENAME_EXCED_RANGE);
    }
    if (startup) {
        DWORD attributes = GetFileAttributesW(executable);
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            return report_error(L"Can't locate mixyd.exe", GetLastError());
        }
        if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
            return report_error(L"Can't launch mixyd.exe", ERROR_DIRECTORY);
        }
        error = configure_startup(command, length);
        if (error) {
            return report_error(L"Can't enable startup", error);
        }
    }
    PROCESS_INFORMATION child;
    error = launch_child(executable, command, &child);
    if (error) {
        return report_error(L"Can't launch mixyd.exe", error);
    }
    CloseHandle(child.hProcess);
    if (startup) {
        wprintf(L"Mixy is set to run in the background now and at sign-in.\n");
    }
    return 0;
}

static void usage(FILE *stream)
{
    fwprintf(stream, L"Mix game and chat audio with your Mixy dial.\n\n"
        L"Usage: mixy.exe [--port COM4] [--chat-app EXE ...] [MODE]\n\n"
        L"  --port PORT        Override serial port autodetection.\n"
        L"  --chat-app EXE     Repeat for multiple apps (default: Discord.exe).\n"
        L"  -h, --help         Show this help.\n"
        L"  --background       Run without a console window.\n"
        L"  --enable-startup   Start Mixy now and at sign-in.\n"
        L"  --disable-startup  Remove Mixy from Startup apps.\n"
        L"  --quit             Stop the running copy of Mixy.\n");
}

static bool parse_args(int argc, wchar_t **argv, Options *options)
{
    static const struct {
        const wchar_t *arg;
        Mode mode;
    } modes[] = {
        {L"--background", BACKGROUND},
        {L"--enable-startup", ENABLE_STARTUP},
        {L"--disable-startup", DISABLE_STARTUP},
        {L"--quit", QUIT},
    };
    const size_t mode_count = sizeof(modes) / sizeof(*modes);

    // Reuse consumed argv slots for chat apps instead of allocating a second list.
    options->chat_apps = argv + 1;
    for (int i = 1; i < argc; i++) {
        wchar_t *arg = argv[i];
        if (!wcscmp(arg, L"-h") || !wcscmp(arg, L"--help")) {
            options->mode = HELP;
            return true;
        }
        bool port_option = !wcsncmp(arg, L"--port", 6) && (!arg[6] || arg[6] == L'=');
        bool chat_option = !wcsncmp(arg, L"--chat-app", 10) && (!arg[10] || arg[10] == L'=');
        if (port_option || chat_option) {
            wchar_t *value = arg + (port_option ? 6 : 10);
            if (*value == L'=') {
                value++;
            } else if (i + 1 < argc && argv[i + 1][0] != L'-') {
                value = argv[++i];
            }
            if (!*value) {
                fwprintf(stderr, L"Mixy: %ls needs an argument.\n", arg);
                return false;
            }
            if (port_option) {
                options->port = value;
            } else {
                options->chat_apps[options->chat_count++] = value;
            }
            continue;
        }
        size_t mode = 0;
        while (mode < mode_count && wcscmp(arg, modes[mode].arg)) {
            mode++;
        }
        if (mode == mode_count) {
            fwprintf(stderr, L"Mixy: Unrecognized argument %ls.\n", arg);
            return false;
        }
        if (options->mode != FOREGROUND) {
            fwprintf(stderr, L"Mixy: Specify only one mode.\n");
            return false;
        }
        options->mode = modes[mode].mode;
    }
    return true;
}

static int run_cli(HINSTANCE instance, int argc, wchar_t **argv, bool gui)
{
    Options options = {0};
    if (!parse_args(argc, argv, &options)) {
        usage(stderr);
        return 2;
    }
    if (options.mode == HELP) {
        usage(stdout);
        return 0;
    }
    if (options.mode == QUIT) {
        HWND window = FindWindowW(window_class, NULL);
        if (!window) {
            wprintf(L"Mixy is not running.\n");
        } else if (!PostMessageW(window, WM_CLOSE, 0, 0)) {
            return report_error(L"Can't stop Mixy", GetLastError());
        } else {
            wprintf(L"Stopping Mixy.\n");
        }
        return 0;
    }
    if (options.mode == DISABLE_STARTUP) {
        DWORD error = configure_startup(NULL, 0);
        if (error) {
            return report_error(L"Can't disable startup", error);
        }
        wprintf(L"Mixy will no longer start at sign-in. Use --quit to stop it now.\n");
        return 0;
    }
    if (options.mode == ENABLE_STARTUP || (options.mode == BACKGROUND && !gui)) {
        return launch_background(&options);
    }
    return run_host(instance, &options, gui);
}

int wmain(int argc, wchar_t **argv)
{
#if defined(MIXY_BACKGROUND) && MIXY_BACKGROUND
    if (argc == 2 && !wcscmp(argv[1], L"--center-cue")) {
        return render_center_cue();
    }
    return run_cli(GetModuleHandleW(NULL), argc, argv, true);
#else
    return run_cli(GetModuleHandleW(NULL), argc, argv, false);
#endif
}
