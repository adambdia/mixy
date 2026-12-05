#include "platform.h"

#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <stdlib.h>
#include <wchar.h>

static const wchar_t product[] = L"mixy Audio Dial";

DWORD serial_init(Serial *serial)
{
    *serial = (Serial){.io = {.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)}};
    return serial->io.hEvent ? ERROR_SUCCESS : GetLastError();
}

static DWORD finish_io(Host *host, HANDLE serial, OVERLAPPED *io, ULONGLONG deadline,
    DWORD *transferred)
{
    DWORD error = GetLastError();
    if (error != ERROR_IO_PENDING) {
        return error;
    }
    DWORD wake = host_wait(host, io->hEvent, deadline);
    if (wake == WAIT_OBJECT_0) {
        if (GetOverlappedResult(serial, io, transferred, FALSE)) {
            return ERROR_SUCCESS;
        }
        return GetLastError();
    }
    error = wake == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
    // A pending operation still owns the OVERLAPPED and its output buffers.
    CancelIoEx(serial, io);
    GetOverlappedResult(serial, io, transferred, TRUE); // Wait for cancellation to finish.
    return error;
}

static bool is_com_port(const wchar_t *port)
{
    if (_wcsnicmp(port, L"COM", 3) || !port[3]) {
        return false;
    }
    for (const wchar_t *digit = port + 3; *digit; digit++) {
        if (*digit < L'0' || *digit > L'9') {
            return false;
        }
    }
    return true;
}

static bool usb_product(DEVINST node)
{
    enum { USB_ID_LENGTH = sizeof("USB\\VID_0000&PID_0000") - 1 };
    wchar_t instance[MAX_DEVICE_ID_LEN];
    do {
        if (CM_Get_Device_IDW(node, instance, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) {
            break;
        }
        // Walk past composite interfaces (&MI_nn) to the physical USB device.
        if (wcslen(instance) <= USB_ID_LENGTH || _wcsnicmp(instance, L"USB\\VID_", 8) ||
            instance[USB_ID_LENGTH] != L'\\') {
            continue;
        }
        wchar_t description[256];
        ULONG size = sizeof(description);
        DEVPROPTYPE type;
        CONFIGRET result = CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_BusReportedDeviceDesc,
            &type, (BYTE *)description, &size, 0);
        return result == CR_SUCCESS && type == DEVPROP_TYPE_STRING &&
            !wcscmp(description, product);
    } while (CM_Get_Parent(&node, node, 0) == CR_SUCCESS);
    return false;
}

static bool is_mixy_port(DEVINST node)
{
    const DEVPROPKEY *properties[] = {&DEVPKEY_Device_FriendlyName, &DEVPKEY_Device_DeviceDesc};
    wchar_t description[256];
    for (size_t i = 0; i < sizeof(properties) / sizeof(*properties); i++) {
        ULONG size = sizeof(description);
        DEVPROPTYPE type;
        if (CM_Get_DevNode_PropertyW(node, properties[i], &type, (BYTE *)description,
            &size, 0) == CR_SUCCESS && type == DEVPROP_TYPE_STRING &&
            wcsstr(description, product)) {
            return true;
        }
    }
    return usb_product(node);
}

bool serial_find_port(wchar_t port[PORT_CAPACITY])
{
    // GUID_DEVCLASS_PORTS
    static const wchar_t ports[] = L"{4D36E978-E325-11CE-BFC1-08002BE10318}";
    ULONG flags = CM_GETIDLIST_FILTER_CLASS | CM_GETIDLIST_FILTER_PRESENT;
    wchar_t local[512];
    wchar_t *ids = local;
    ULONG length = sizeof(local) / sizeof(*local);
    CONFIGRET result = CM_Get_Device_ID_ListW(ports, ids, length, flags);
    if (result == CR_BUFFER_SMALL) {
        if (CM_Get_Device_ID_List_SizeW(&length, ports, flags) != CR_SUCCESS) {
            return false;
        }
        ids = malloc((size_t)length * sizeof(*ids));
        if (!ids) {
            return false;
        }
        result = CM_Get_Device_ID_ListW(ports, ids, length, flags);
    }
    bool found = false;
    for (wchar_t *id = ids; result == CR_SUCCESS && *id; id += wcslen(id) + 1) {
        DEVINST node;
        if (CM_Locate_DevNodeW(&node, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS ||
            !is_mixy_port(node)) {
            continue;
        }
        HKEY key;
        if (CM_Open_DevNode_Key(node, KEY_QUERY_VALUE, 0, RegDisposition_OpenExisting,
            &key, CM_REGISTRY_HARDWARE) != CR_SUCCESS) {
            continue;
        }
        DWORD size = PORT_CAPACITY * sizeof(*port);
        LSTATUS status = RegGetValueW(key, NULL, L"PortName", RRF_RT_REG_SZ, NULL, port, &size);
        RegCloseKey(key);
        if (status == ERROR_SUCCESS && is_com_port(port)) {
            found = true;
            break;
        }
    }
    if (ids != local) {
        free(ids);
    }
    return found;
}

DWORD serial_open(Serial *serial, const wchar_t *port)
{
    wchar_t path[PORT_CAPACITY + 4];
    if (is_com_port(port)) {
        size_t length = wcslen(port) + 1;
        if (length > PORT_CAPACITY) {
            return ERROR_FILENAME_EXCED_RANGE;
        }
        wmemcpy(path, L"\\\\.\\", 4);
        wmemcpy(path + 4, port, length);
        port = path;
    }
    HANDLE file = CreateFileW(port, GENERIC_READ | GENERIC_WRITE, 0, NULL,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return GetLastError();
    }
    DCB config = {.DCBlength = sizeof(config)};
    // Drain only bytes already queued.
    COMMTIMEOUTS timeouts = {.ReadIntervalTimeout = MAXDWORD};
    if (GetCommState(file, &config)) {
        config.BaudRate = CBR_9600;
        config.ByteSize = 8;
        config.Parity = NOPARITY;
        config.StopBits = ONESTOPBIT;
        config.fBinary = TRUE;
        config.fParity = FALSE;
        config.fOutxCtsFlow = FALSE;
        config.fOutxDsrFlow = FALSE;
        config.fDtrControl = DTR_CONTROL_ENABLE;
        config.fDsrSensitivity = FALSE;
        config.fOutX = FALSE;
        config.fInX = FALSE;
        config.fErrorChar = FALSE;
        config.fNull = FALSE;
        config.fRtsControl = RTS_CONTROL_ENABLE;
        config.fAbortOnError = FALSE;
        if (SetCommState(file, &config) && SetCommTimeouts(file, &timeouts) &&
            SetCommMask(file, EV_RXCHAR) && PurgeComm(file, PURGE_RXCLEAR)) {
            serial->file = file;
            serial->drain = false;
            return ERROR_SUCCESS;
        }
    }
    DWORD error = GetLastError();
    CloseHandle(file);
    return error;
}

DWORD serial_receive(Serial *serial, Host *host, ULONGLONG deadline,
    char *bytes, DWORD capacity, DWORD *size)
{
    if (!serial->drain) {
        // Sleep for new bytes instead of polling the port.
        DWORD event, unused;
        if (!WaitCommEvent(serial->file, &event, &serial->io)) {
            DWORD error = finish_io(host, serial->file, &serial->io, deadline, &unused);
            if (error) {
                return error;
            }
        }
    }
    if (!ReadFile(serial->file, bytes, capacity, size, &serial->io)) {
        DWORD error = finish_io(host, serial->file, &serial->io, deadline, size);
        if (error) {
            return error;
        }
    }
    // A full buffer can leave more bytes ready without another receive event.
    serial->drain = *size == capacity;
    return ERROR_SUCCESS;
}

void serial_close(Serial *serial)
{
    CloseHandle(serial->file);
}

void serial_destroy(Serial *serial)
{
    CloseHandle(serial->io.hEvent);
}
