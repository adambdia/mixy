#ifndef MIXY_WINDOWS_PLATFORM_H
#define MIXY_WINDOWS_PLATFORM_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "dial.h"

enum { PORT_CAPACITY = 32, PATH_CAPACITY = 32768 };

typedef struct {
    bool stopping;
    bool ports_changed;
    bool log;
} Host;

// Pump window messages while waiting for I/O, or for a port change if ready is NULL.
DWORD host_wait(Host *host, HANDLE ready, ULONGLONG deadline);

typedef struct {
    HANDLE file;
    OVERLAPPED io;
    bool drain;
} Serial;

// A read always finishes or cancels its I/O before returning.
DWORD serial_init(Serial *serial);
bool serial_find_port(wchar_t port[PORT_CAPACITY]);
DWORD serial_open(Serial *serial, const wchar_t *port);
DWORD serial_receive(Serial *serial, Host *host, ULONGLONG deadline,
    char *bytes, DWORD capacity, DWORD *size);
void serial_close(Serial *serial);
void serial_destroy(Serial *serial);

typedef struct IMMDeviceEnumerator IMMDeviceEnumerator;
typedef struct IAudioSessionManager2 IAudioSessionManager2;
typedef struct Session Session;

typedef struct {
    IMMDeviceEnumerator *devices;
    IAudioSessionManager2 **managers;
    size_t manager_count;
    size_t manager_capacity;
    Session *sessions;
    size_t count;
    size_t capacity;
    ULONGLONG idle_at;
    DialMix previous_mix;
    int previous_position;
    DWORD own_pid;
    DWORD cue_pid;
    wchar_t **chat_apps;
    int chat_count;
} Mixer;

// The dial thread owns the mixer. Reset restores app volumes and releases COM.
void mixer_init(Mixer *mixer, wchar_t **chat_apps, int chat_count);
HRESULT mixer_update(Mixer *mixer, const DialSample *sample, ULONGLONG now);
HRESULT mixer_reset(Mixer *mixer);

#endif
