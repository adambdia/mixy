#define COBJMACROS
#include "platform.h"

#include <initguid.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

enum { CENTER_IDLE_MS = 750 };

struct Session {
    wchar_t *id;
    IAudioSessionControl2 *control;
    ISimpleAudioVolume *volume;
    float baseline;
    float last;
    bool chat;
    bool seen;
    bool adjusted;
};

typedef struct {
    SLIST_ENTRY link;
    IAudioSessionControl *control;
} PendingSession;

// Core Audio calls these objects on its own threads. Only the dial thread touches
// Mixer; callbacks only queue new sessions or mark work for the next dial reading.
static SLIST_HEADER pending_sessions;
static LONG pending_oom;
static LONG endpoints_changed;
static LONG volumes_changed;
static LONG sessions_expired;
static LONG endpoint_refs = 1;
static LONG session_refs = 1;
static LONG event_refs = 1;
static const GUID mix_context = {0x77354b06, 0xd298, 0x4e01,
    {0x85, 0x73, 0xab, 0x21, 0x91, 0xc4, 0x6e, 0xe2}};

static ULONG WINAPI endpoint_addref(IMMNotificationClient *self)
{
    (void)self;
    return InterlockedIncrement(&endpoint_refs);
}

static ULONG WINAPI endpoint_release(IMMNotificationClient *self)
{
    (void)self;
    return InterlockedDecrement(&endpoint_refs);
}

static HRESULT WINAPI endpoint_interface(IMMNotificationClient *self, REFIID iid, void **out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = NULL;
    if (!IsEqualIID(iid, &IID_IUnknown) && !IsEqualIID(iid, &IID_IMMNotificationClient)) {
        return E_NOINTERFACE;
    }
    *out = self;
    endpoint_addref(self);
    return S_OK;
}

static HRESULT WINAPI endpoint_changed(IMMNotificationClient *self, LPCWSTR id)
{
    (void)self;
    (void)id;
    InterlockedExchange(&endpoints_changed, 1);
    return S_OK;
}

static HRESULT WINAPI endpoint_state(IMMNotificationClient *self, LPCWSTR id, DWORD state)
{
    (void)state;
    return endpoint_changed(self, id);
}

static HRESULT WINAPI endpoint_default(IMMNotificationClient *self, EDataFlow flow,
    ERole role, LPCWSTR id)
{
    (void)self;
    (void)flow;
    (void)role;
    (void)id;
    return S_OK; // All active render endpoints are already mixed.
}

static HRESULT WINAPI endpoint_property(IMMNotificationClient *self, LPCWSTR id, PROPERTYKEY key)
{
    (void)self;
    (void)id;
    (void)key;
    return S_OK;
}

static IMMNotificationClientVtbl endpoint_vtable = {
    .QueryInterface = endpoint_interface,
    .AddRef = endpoint_addref,
    .Release = endpoint_release,
    .OnDeviceStateChanged = endpoint_state,
    .OnDeviceAdded = endpoint_changed,
    .OnDeviceRemoved = endpoint_changed,
    .OnDefaultDeviceChanged = endpoint_default,
    .OnPropertyValueChanged = endpoint_property,
};
static IMMNotificationClient endpoint_notifications = {.lpVtbl = &endpoint_vtable};

static ULONG WINAPI session_addref(IAudioSessionNotification *self)
{
    (void)self;
    return InterlockedIncrement(&session_refs);
}

static ULONG WINAPI session_release(IAudioSessionNotification *self)
{
    (void)self;
    return InterlockedDecrement(&session_refs);
}

static HRESULT WINAPI session_interface(IAudioSessionNotification *self, REFIID iid, void **out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = NULL;
    if (!IsEqualIID(iid, &IID_IUnknown) && !IsEqualIID(iid, &IID_IAudioSessionNotification)) {
        return E_NOINTERFACE;
    }
    *out = self;
    session_addref(self);
    return S_OK;
}

static HRESULT WINAPI session_created(IAudioSessionNotification *self,
    IAudioSessionControl *control)
{
    (void)self;
    PendingSession *session = _aligned_malloc(sizeof(*session), MEMORY_ALLOCATION_ALIGNMENT);
    if (!session) {
        InterlockedExchange(&pending_oom, 1);
        return E_OUTOFMEMORY;
    }
    IAudioSessionControl_AddRef(control);
    session->control = control;
    InterlockedPushEntrySList(&pending_sessions, &session->link);
    return S_OK;
}

static IAudioSessionNotificationVtbl session_vtable = {
    .QueryInterface = session_interface,
    .AddRef = session_addref,
    .Release = session_release,
    .OnSessionCreated = session_created,
};
static IAudioSessionNotification session_notifications = {.lpVtbl = &session_vtable};

static ULONG WINAPI audio_event_addref(IAudioSessionEvents *self)
{
    (void)self;
    return InterlockedIncrement(&event_refs);
}

static ULONG WINAPI audio_event_release(IAudioSessionEvents *self)
{
    (void)self;
    return InterlockedDecrement(&event_refs);
}

static HRESULT WINAPI audio_event_interface(IAudioSessionEvents *self, REFIID iid, void **out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = NULL;
    if (!IsEqualIID(iid, &IID_IUnknown) && !IsEqualIID(iid, &IID_IAudioSessionEvents)) {
        return E_NOINTERFACE;
    }
    *out = self;
    audio_event_addref(self);
    return S_OK;
}

static HRESULT WINAPI audio_event_label(IAudioSessionEvents *self, LPCWSTR name, LPCGUID context)
{
    (void)self;
    (void)name;
    (void)context;
    return S_OK;
}

static HRESULT WINAPI audio_event_volume(IAudioSessionEvents *self, float gain,
    BOOL muted, LPCGUID context)
{
    (void)self;
    (void)gain;
    (void)muted;
    if (!context || !IsEqualGUID(context, &mix_context)) {
        InterlockedExchange(&volumes_changed, 1);
    }
    return S_OK;
}

static HRESULT WINAPI audio_event_channels(IAudioSessionEvents *self, DWORD channels,
    float *gains, DWORD changed, LPCGUID context)
{
    (void)self;
    (void)channels;
    (void)gains;
    (void)changed;
    (void)context;
    return S_OK;
}

static HRESULT WINAPI audio_event_group(IAudioSessionEvents *self, LPCGUID group, LPCGUID context)
{
    (void)self;
    (void)group;
    (void)context;
    return S_OK;
}

static HRESULT WINAPI audio_event_state(IAudioSessionEvents *self, AudioSessionState state)
{
    (void)self;
    if (state == AudioSessionStateExpired) {
        InterlockedExchange(&sessions_expired, 1);
    }
    return S_OK;
}

static HRESULT WINAPI audio_event_disconnect(IAudioSessionEvents *self,
    AudioSessionDisconnectReason reason)
{
    (void)self;
    (void)reason;
    InterlockedExchange(&endpoints_changed, 1);
    return S_OK;
}

static IAudioSessionEventsVtbl audio_event_vtable = {
    .QueryInterface = audio_event_interface,
    .AddRef = audio_event_addref,
    .Release = audio_event_release,
    .OnDisplayNameChanged = audio_event_label,
    .OnIconPathChanged = audio_event_label,
    .OnSimpleVolumeChanged = audio_event_volume,
    .OnChannelVolumeChanged = audio_event_channels,
    .OnGroupingParamChanged = audio_event_group,
    .OnStateChanged = audio_event_state,
    .OnSessionDisconnected = audio_event_disconnect,
};
static IAudioSessionEvents audio_events = {.lpVtbl = &audio_event_vtable};

void mixer_init(Mixer *mixer, wchar_t **chat_apps, int chat_count)
{
    InitializeSListHead(&pending_sessions);
    *mixer = (Mixer){
        .own_pid = GetCurrentProcessId(), .previous_position = -1,
        .chat_apps = chat_apps, .chat_count = chat_count,
    };
}

// Sessions can disappear between enumeration and a COM call.
static HRESULT audio_status(HRESULT status)
{
    if (status == AUDCLNT_E_DEVICE_INVALIDATED ||
        status == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
        return S_OK;
    }
    return status;
}

static HRESULT restore_session(Session *session)
{
    IAudioSessionControl2_UnregisterAudioSessionNotification(session->control, &audio_events);
    HRESULT status = S_OK;
    if (session->adjusted && session->baseline != session->last) {
        float level;
        status = ISimpleAudioVolume_GetMasterVolume(session->volume, &level);
        if (SUCCEEDED(status) && level == session->last) {
            status = ISimpleAudioVolume_SetMasterVolume(session->volume,
                session->baseline, &mix_context);
        }
    }
    ISimpleAudioVolume_Release(session->volume);
    IAudioSessionControl2_Release(session->control);
    CoTaskMemFree(session->id);
    return audio_status(status);
}

static HRESULT remove_session(Mixer *mixer, size_t index)
{
    Session *session = &mixer->sessions[index];
    HRESULT status = restore_session(session);
    if (index < --mixer->count) {
        *session = mixer->sessions[mixer->count];
    }
    return status;
}

static size_t app_length(const wchar_t *name)
{
    size_t length = wcslen(name);
    if (length >= 4 && CompareStringOrdinal(name + length - 4, 4,
        L".exe", 4, TRUE) == CSTR_EQUAL) {
        length -= 4;
    }
    return length;
}

static bool is_chat(DWORD pid, const Mixer *mixer)
{
    if (!pid) {
        return false;
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) {
        return false;
    }
    wchar_t short_image[MAX_PATH];
    wchar_t *image = short_image;
    DWORD length = MAX_PATH;
    BOOL queried = QueryFullProcessImageNameW(process, 0, image, &length);
    if (!queried && GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        image = malloc(PATH_CAPACITY * sizeof(*image));
        if (image) {
            length = PATH_CAPACITY;
            queried = QueryFullProcessImageNameW(process, 0, image, &length);
        }
    }
    bool chat = false;
    if (queried) {
        const wchar_t *name = wcsrchr(image, L'\\');
        name = name ? name + 1 : image;
        int name_size = (int)app_length(name);
        if (!mixer->chat_count) {
            chat = CompareStringOrdinal(name, name_size, L"Discord", 7, TRUE) == CSTR_EQUAL;
        }
        for (int i = 0; i < mixer->chat_count; i++) {
            const wchar_t *app = mixer->chat_apps[i];
            if (CompareStringOrdinal(name, name_size, app, (int)app_length(app),
                TRUE) == CSTR_EQUAL) {
                chat = true;
                break;
            }
        }
    }
    if (image != short_image) {
        free(image);
    }
    return chat;
}

static HRESULT remember_session(Mixer *mixer, IAudioSessionControl2 *control)
{
    AudioSessionState state;
    HRESULT status = IAudioSessionControl2_GetState(control, &state);
    if (FAILED(status) || state == AudioSessionStateExpired) {
        return status;
    }
    wchar_t *id;
    status = IAudioSessionControl2_GetSessionInstanceIdentifier(control, &id);
    if (FAILED(status)) {
        return status;
    }
    for (size_t i = 0; i < mixer->count; i++) {
        if (!wcscmp(mixer->sessions[i].id, id)) {
            mixer->sessions[i].seen = true;
            CoTaskMemFree(id);
            return S_OK;
        }
    }
    DWORD pid;
    status = IAudioSessionControl2_GetProcessId(control, &pid);
    if (FAILED(status) || pid == mixer->own_pid || (mixer->cue_pid && pid == mixer->cue_pid)) {
        CoTaskMemFree(id);
        return status;
    }
    if (mixer->count == mixer->capacity) {
        size_t capacity = mixer->capacity ? mixer->capacity * 2 : 16;
        Session *sessions = realloc(mixer->sessions, capacity * sizeof(*sessions));
        if (!sessions) {
            CoTaskMemFree(id);
            return E_OUTOFMEMORY;
        }
        mixer->sessions = sessions;
        mixer->capacity = capacity;
    }
    ISimpleAudioVolume *volume;
    status = IAudioSessionControl2_QueryInterface(control, &IID_ISimpleAudioVolume,
        (void **)&volume);
    if (FAILED(status)) {
        CoTaskMemFree(id);
        return status;
    }
    status = IAudioSessionControl2_RegisterAudioSessionNotification(control, &audio_events);
    if (FAILED(status)) {
        ISimpleAudioVolume_Release(volume);
        CoTaskMemFree(id);
        return status;
    }
    IAudioSessionControl2_AddRef(control);
    mixer->sessions[mixer->count++] = (Session){
        .id = id, .control = control, .volume = volume,
        .chat = is_chat(pid, mixer), .seen = true,
    };
    return S_OK;
}

static HRESULT add_session(Mixer *mixer, IAudioSessionControl *base)
{
    IAudioSessionControl2 *control;
    HRESULT status = IAudioSessionControl_QueryInterface(base, &IID_IAudioSessionControl2,
        (void **)&control);
    if (SUCCEEDED(status)) {
        status = remember_session(mixer, control);
        IAudioSessionControl2_Release(control);
    }
    return audio_status(status);
}

static HRESULT take_notifications(Mixer *mixer)
{
    HRESULT status = InterlockedExchange(&pending_oom, 0) ? E_OUTOFMEMORY : S_OK;
    SLIST_ENTRY *entry = InterlockedFlushSList(&pending_sessions);
    while (entry) {
        PendingSession *session = CONTAINING_RECORD(entry, PendingSession, link);
        entry = entry->Next;
        if (mixer && SUCCEEDED(status)) {
            status = add_session(mixer, session->control);
        }
        IAudioSessionControl_Release(session->control);
        _aligned_free(session);
    }
    return status;
}

static void stop_session_watchers(Mixer *mixer)
{
    while (mixer->manager_count) {
        IAudioSessionManager2 *manager = mixer->managers[--mixer->manager_count];
        IAudioSessionManager2_UnregisterSessionNotification(manager, &session_notifications);
        IAudioSessionManager2_Release(manager);
    }
    take_notifications(NULL);
}

HRESULT mixer_reset(Mixer *mixer)
{
    HRESULT status = S_OK;
    if (mixer->devices) {
        IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(mixer->devices,
            &endpoint_notifications);
        stop_session_watchers(mixer);
        while (mixer->count) {
            HRESULT restored = restore_session(&mixer->sessions[--mixer->count]);
            if (FAILED(restored)) {
                status = restored;
            }
        }
        IMMDeviceEnumerator_Release(mixer->devices);
        CoUninitialize();
    }
    free(mixer->sessions);
    free(mixer->managers);
    *mixer = (Mixer){
        .previous_position = -1, .own_pid = mixer->own_pid,
        .cue_pid = mixer->cue_pid, .chat_apps = mixer->chat_apps,
        .chat_count = mixer->chat_count,
    };
    return status;
}

static HRESULT watch_sessions(Mixer *mixer, IMMDevice *device)
{
    if (mixer->manager_count == mixer->manager_capacity) {
        size_t capacity = mixer->manager_capacity ? mixer->manager_capacity * 2 : 4;
        IAudioSessionManager2 **managers = realloc(mixer->managers,
            capacity * sizeof(*managers));
        if (!managers) {
            return E_OUTOFMEMORY;
        }
        mixer->managers = managers;
        mixer->manager_capacity = capacity;
    }
    IAudioSessionManager2 *manager;
    HRESULT status = IMMDevice_Activate(device, &IID_IAudioSessionManager2,
        CLSCTX_ALL, NULL, (void **)&manager);
    if (FAILED(status)) {
        return status;
    }
    status = IAudioSessionManager2_RegisterSessionNotification(manager, &session_notifications);
    if (FAILED(status)) {
        IAudioSessionManager2_Release(manager);
        return status;
    }
    mixer->managers[mixer->manager_count++] = manager;
    IAudioSessionEnumerator *listing;
    status = IAudioSessionManager2_GetSessionEnumerator(manager, &listing);
    if (FAILED(status)) {
        return status;
    }
    // GetCount arms OnSessionCreated on this manager and gives us the initial snapshot.
    int count;
    status = IAudioSessionEnumerator_GetCount(listing, &count);
    for (int i = 0; SUCCEEDED(status) && i < count; i++) {
        IAudioSessionControl *base;
        status = IAudioSessionEnumerator_GetSession(listing, i, &base);
        if (SUCCEEDED(status)) {
            status = add_session(mixer, base);
            IAudioSessionControl_Release(base);
        }
        status = audio_status(status);
    }
    IAudioSessionEnumerator_Release(listing);
    return status;
}

static HRESULT refresh_sessions(Mixer *mixer)
{
    stop_session_watchers(mixer);
    for (size_t i = 0; i < mixer->count; i++) {
        mixer->sessions[i].seen = false;
    }
    IMMDeviceCollection *devices;
    HRESULT status = IMMDeviceEnumerator_EnumAudioEndpoints(mixer->devices,
        eRender, DEVICE_STATE_ACTIVE, &devices);
    if (SUCCEEDED(status)) {
        UINT count;
        status = IMMDeviceCollection_GetCount(devices, &count);
        for (UINT i = 0; SUCCEEDED(status) && i < count; i++) {
            IMMDevice *device;
            status = IMMDeviceCollection_Item(devices, i, &device);
            if (SUCCEEDED(status)) {
                status = watch_sessions(mixer, device);
                IMMDevice_Release(device);
            }
            status = audio_status(status);
        }
        IMMDeviceCollection_Release(devices);
    }
    status = audio_status(status);
    if (FAILED(status)) {
        return status;
    }
    for (size_t i = 0; i < mixer->count;) {
        if (mixer->sessions[i].seen) {
            i++;
            continue;
        }
        HRESULT restored = remove_session(mixer, i);
        if (FAILED(restored)) {
            status = restored;
        }
    }
    return status;
}

static HRESULT mix_sample(Mixer *mixer, int dial, DialMix mix)
{
    if (!mixer->devices) {
        HRESULT status = CoInitializeEx(NULL, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE);
        if (FAILED(status)) {
            return status;
        }
        IMMDeviceEnumerator *devices;
        status = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL,
            CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&devices);
        if (FAILED(status)) {
            CoUninitialize();
            return status;
        }
        status = IMMDeviceEnumerator_RegisterEndpointNotificationCallback(devices,
            &endpoint_notifications);
        if (FAILED(status)) {
            IMMDeviceEnumerator_Release(devices);
            CoUninitialize();
            return status;
        }
        mixer->devices = devices;
        InterlockedExchange(&endpoints_changed, 1);
    }
    bool rescan = InterlockedExchange(&endpoints_changed, 0);
    if (rescan) {
        HRESULT status = refresh_sessions(mixer);
        if (FAILED(status)) {
            return status;
        }
    }
    size_t old_session_count = mixer->count;
    HRESULT status = take_notifications(mixer);
    if (FAILED(status)) {
        return status;
    }
    bool volume_changed = InterlockedExchange(&volumes_changed, 0);
    bool expired = InterlockedExchange(&sessions_expired, 0);
    bool dial_moved = dial != mixer->previous_position;
    bool new_session = old_session_count != mixer->count;
    if (!dial_moved && !volume_changed && !expired && !rescan && !new_session) {
        return S_OK;
    }
    bool gain_changed[] = {
        mix.desktop != mixer->previous_mix.desktop, mix.chat != mixer->previous_mix.chat,
    };
    mixer->previous_position = dial;
    mixer->previous_mix = mix;
    double desktop = mix.desktop / 100.0;
    double chat = mix.chat / 100.0;
    // Preserve the original Windows port's cubic volume curve.
    double gains[] = {desktop * desktop * desktop, chat * chat * chat};
    for (size_t i = 0; i < mixer->count;) {
        Session *session = &mixer->sessions[i];
        if (expired) {
            AudioSessionState state;
            status = IAudioSessionControl2_GetState(session->control, &state);
            if (FAILED(audio_status(status))) {
                return status;
            }
            if (FAILED(status) || state == AudioSessionStateExpired) {
                // Removal swaps the last session into this slot.
                status = remove_session(mixer, i);
                if (FAILED(status)) {
                    return status;
                }
                continue;
            }
        }
        i++;
        if (session->adjusted && !volume_changed && !gain_changed[session->chat]) {
            continue;
        }
        float level;
        status = ISimpleAudioVolume_GetMasterVolume(session->volume, &level);
        if (FAILED(status)) {
            if (FAILED(audio_status(status))) {
                return status;
            }
            continue;
        }
        // An external mixer change becomes the new unattenuated level.
        if (!session->adjusted || level != session->last) {
            session->baseline = level;
        }
        float target = (float)(session->baseline * gains[session->chat]);
        if (target != level) {
            status = ISimpleAudioVolume_SetMasterVolume(session->volume, target, &mix_context);
            if (FAILED(status)) {
                if (FAILED(audio_status(status))) {
                    return status;
                }
                continue;
            }
        }
        session->last = target;
        session->adjusted = true;
    }
#if !defined(MIXY_BACKGROUND)
    if (dial_moved) {
        wprintf(L"Setting volume: %.2f, %.2f\n", desktop, chat);
        fflush(stdout);
    }
#endif
    return S_OK;
}

HRESULT mixer_update(Mixer *mixer, const DialSample *sample, ULONGLONG now)
{
    if (!sample->mix.centered) {
        mixer->idle_at = 0;
    } else if (!mixer->devices) {
        return S_OK;
    } else if (!mixer->idle_at) {
        // Apply full volume now; release the sessions only if the dial stays centered.
        mixer->idle_at = now + CENTER_IDLE_MS;
    } else if (now >= mixer->idle_at) {
        return mixer_reset(mixer);
    }
    return mix_sample(mixer, sample->position, sample->mix);
}

