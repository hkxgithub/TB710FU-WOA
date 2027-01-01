#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <setupapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>
#include <ctype.h>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "advapi32.lib")

#define SERVICE_NAME_W      L"HP1020Bridge"
#define LISTEN_HOST         "127.0.0.1"
#define LISTEN_PORT         9100
#define DATA_DIR_W          L"C:\\ProgramData\\HP1020Bridge"
#define LOG_PATH_W          L"C:\\ProgramData\\HP1020Bridge\\bridge.log"
#define IOCTL_USBPRINT_GET_1284_ID  0x00220034U
#define FW_BOOT_WAIT_MS     4000U
#define IO_CHUNK_BYTES      65536U

static const GUID kGuidDevInterfaceUsbPrint = {
    0x28d78fad, 0x5a12, 0x11d1,
    { 0xae, 0x5b, 0x00, 0x00, 0xf8, 0x03, 0xa8, 0xc2 }
};

static SERVICE_STATUS_HANDLE g_SvcHandle = NULL;
static SERVICE_STATUS g_SvcStatus;
static HANDLE g_StopEvent = NULL;
static CRITICAL_SECTION g_LogLock;
static BOOL g_LogToStdout = FALSE;
static wchar_t g_ExeDir[MAX_PATH];
static LONG g_JobCounter = 0;

static void init_exe_dir(void) {
    DWORD n = GetModuleFileNameW(NULL, g_ExeDir, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        wchar_t *slash = wcsrchr(g_ExeDir, L'\\');
        if (slash) *slash = L'\0';
    } else {
        wcscpy_s(g_ExeDir, MAX_PATH, L"C:\\Program Files\\HP1020Bridge");
    }
}

static void log_msg(const char *fmt, ...) {
    char body[1024];
    char line[1200];
    SYSTEMTIME st;
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);

    GetLocalTime(&st);
    int len = snprintf(line, sizeof(line), "[%04u-%02u-%02u %02u:%02u:%02u.%03u] %s\r\n",
                       st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, body);
    if (len <= 0) return;
    if (len >= (int)sizeof(line)) len = (int)sizeof(line) - 1;

    EnterCriticalSection(&g_LogLock);
    CreateDirectoryW(DATA_DIR_W, NULL);
    HANDLE hf = CreateFileW(LOG_PATH_W, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(hf, line, (DWORD)len, &wr, NULL);
        CloseHandle(hf);
    }
    if (g_LogToStdout) {
        fwrite(line, 1, (size_t)len, stdout);
        fflush(stdout);
    }
    LeaveCriticalSection(&g_LogLock);
}

static void resolve_tool_path(const wchar_t *rel, wchar_t *out, DWORD outChars) {
    swprintf_s(out, outChars, L"%s\\%s", g_ExeDir, rel);
    if (GetFileAttributesW(out) == INVALID_FILE_ATTRIBUTES) {
        swprintf_s(out, outChars, L"C:\\Program Files\\HP1020Bridge\\%s", rel);
    }
}

static BOOL contains_ci_w(const wchar_t *haystack, const wchar_t *needle) {
    size_t nlen = wcslen(needle);
    if (nlen == 0) return TRUE;
    for (const wchar_t *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && towlower(p[i]) == towlower(needle[i])) {
            i++;
        }
        if (i == nlen) return TRUE;
    }
    return FALSE;
}

static BOOL find_hp1020_usb_path(wchar_t *outPath, DWORD outChars) {
    HDEVINFO info = SetupDiGetClassDevsW(&kGuidDevInterfaceUsbPrint, NULL, NULL,
                                         DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (info == INVALID_HANDLE_VALUE) {
        return FALSE;
    }

    BOOL found = FALSE;
    SP_DEVICE_INTERFACE_DATA ifData;
    ifData.cbSize = sizeof(ifData);

    for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(info, NULL, &kGuidDevInterfaceUsbPrint, idx, &ifData); idx++) {
        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailW(info, &ifData, NULL, 0, &needed, NULL);
        if (needed == 0 || needed > 4096) continue;

        PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)malloc(needed);
        if (!detail) continue;
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        if (SetupDiGetDeviceInterfaceDetailW(info, &ifData, detail, needed, NULL, NULL)) {
            if (contains_ci_w(detail->DevicePath, L"vid_03f0&pid_2b17")) {
                wcsncpy_s(outPath, outChars, detail->DevicePath, _TRUNCATE);
                found = TRUE;
            }
        }
        free(detail);
        if (found) break;
    }

    SetupDiDestroyDeviceInfoList(info);
    return found;
}

static BOOL query_ieee1284_id(HANDLE hDev, char *outId, size_t outSize) {
    unsigned char buf[1024];
    DWORD ret = 0;
    memset(buf, 0, sizeof(buf));
    outId[0] = '\0';

    if (!DeviceIoControl(hDev, IOCTL_USBPRINT_GET_1284_ID, NULL, 0,
                         buf, (DWORD)sizeof(buf) - 1, &ret, NULL)) {
        return FALSE;
    }
    if (ret <= 2) return FALSE;

    size_t start = 2;
    size_t len = (size_t)ret - 2;
    if (len >= outSize) len = outSize - 1;
    memcpy(outId, buf + start, len);
    outId[len] = '\0';
    for (size_t i = 0; i < len; i++) {
        if (outId[i] == '\0') outId[i] = ' ';
    }
    return TRUE;
}

static BOOL write_file_to_handle(HANDLE hDst, const wchar_t *srcPath, ULONGLONG *outBytes) {
    HANDLE hSrc = CreateFileW(srcPath, GENERIC_READ, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hSrc == INVALID_HANDLE_VALUE) {
        log_msg("ERROR: cannot open source file (%lu)", GetLastError());
        return FALSE;
    }

    unsigned char *buf = (unsigned char *)malloc(IO_CHUNK_BYTES);
    if (!buf) {
        CloseHandle(hSrc);
        return FALSE;
    }

    BOOL ok = TRUE;
    ULONGLONG total = 0;
    for (;;) {
        DWORD rd = 0;
        if (!ReadFile(hSrc, buf, IO_CHUNK_BYTES, &rd, NULL)) {
            log_msg("ERROR: ReadFile failed (%lu)", GetLastError());
            ok = FALSE;
            break;
        }
        if (rd == 0) break;

        DWORD off = 0;
        while (off < rd) {
            DWORD wr = 0;
            if (!WriteFile(hDst, buf + off, rd - off, &wr, NULL) || wr == 0) {
                log_msg("ERROR: WriteFile to USB failed (%lu) after %llu bytes", GetLastError(), total);
                ok = FALSE;
                break;
            }
            off += wr;
            total += wr;
        }
        if (!ok) break;
    }

    free(buf);
    CloseHandle(hSrc);
    if (outBytes) *outBytes = total;
    return ok;
}

static int ensure_firmware(const wchar_t *devPath, BOOL forceUpload) {
    HANDLE h = CreateFileW(devPath, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        log_msg("ERROR: CreateFileW(USB) failed (%lu)", GetLastError());
        return -1;
    }

    char idStr[1024];
    BOOL gotId = query_ieee1284_id(h, idStr, sizeof(idStr));
    if (gotId) {
        log_msg("USB 1284 ID: %s", idStr);
    } else {
        log_msg("WARN: IOCTL_USBPRINT_GET_1284_ID failed (%lu)", GetLastError());
    }

    if (!forceUpload && gotId && strstr(idStr, "FWVER:") != NULL) {
        CloseHandle(h);
        return 0;
    }

    wchar_t fwPath[MAX_PATH];
    resolve_tool_path(L"sihp1020.dl", fwPath, MAX_PATH);
    log_msg("Uploading firmware sihp1020.dl ...");
    ULONGLONG sent = 0;
    BOOL ok = write_file_to_handle(h, fwPath, &sent);
    CloseHandle(h);
    if (!ok) {
        return -1;
    }
    log_msg("Firmware uploaded (%llu bytes). Waiting %u ms for printer boot...", sent, FW_BOOT_WAIT_MS);
    Sleep(FW_BOOT_WAIT_MS);
    return 1;
}

static BOOL run_process_wait(wchar_t *cmdLine, HANDLE hStdin, HANDLE hStdout, DWORD *outExit) {
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    BOOL inherit = FALSE;
    if (hStdin != INVALID_HANDLE_VALUE || hStdout != INVALID_HANDLE_VALUE) {
        si.dwFlags |= STARTF_USESTDHANDLES;
        si.hStdInput = (hStdin != INVALID_HANDLE_VALUE) ? hStdin : GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = (hStdout != INVALID_HANDLE_VALUE) ? hStdout : GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        inherit = TRUE;
    }

    if (!CreateProcessW(NULL, cmdLine, NULL, NULL, inherit, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        log_msg("ERROR: CreateProcessW failed (%lu)", GetLastError());
        return FALSE;
    }

    WaitForSingleObject(pi.hProcess, 180000U);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (outExit) *outExit = code;
    return TRUE;
}

static BOOL get_file_size_u64(const wchar_t *path, ULONGLONG *outSz) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return FALSE;
    LARGE_INTEGER li;
    li.LowPart = fad.nFileSizeLow;
    li.HighPart = (LONG)fad.nFileSizeHigh;
    *outSz = (ULONGLONG)li.QuadPart;
    return TRUE;
}

static BOOL convert_pdf_to_zjs(const wchar_t *pdfPath, const wchar_t *zjsPath) {
    wchar_t gsExe[MAX_PATH], fooExe[MAX_PATH], pbmPath[MAX_PATH];
    resolve_tool_path(L"gs\\gswin64c.exe", gsExe, MAX_PATH);
    resolve_tool_path(L"foo2zjs.exe", fooExe, MAX_PATH);
    swprintf_s(pbmPath, MAX_PATH, L"%s.pbm", pdfPath);

    wchar_t cmd[2048];
    swprintf_s(cmd, 2048,
               L"\"%s\" -q -dBATCH -dSAFER -dNOPAUSE -sDEVICE=pbmraw -r600x600 -sOutputFile=\"%s\" \"%s\"",
               gsExe, pbmPath, pdfPath);
    DWORD exitCode = 1;
    if (!run_process_wait(cmd, INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, &exitCode) || exitCode != 0) {
        log_msg("ERROR: Ghostscript rasterization failed (exit=%lu)", exitCode);
        DeleteFileW(pbmPath);
        return FALSE;
    }

    ULONGLONG pbmSz = 0;
    if (!get_file_size_u64(pbmPath, &pbmSz) || pbmSz == 0) {
        log_msg("ERROR: PBM output missing or empty");
        DeleteFileW(pbmPath);
        return FALSE;
    }
    log_msg("Rasterized PBM: %llu bytes", pbmSz);

    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;

    HANDLE hPbm = CreateFileW(pbmPath, GENERIC_READ, FILE_SHARE_READ, &sa,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hPbm == INVALID_HANDLE_VALUE) {
        log_msg("ERROR: open PBM failed (%lu)", GetLastError());
        DeleteFileW(pbmPath);
        return FALSE;
    }

    HANDLE hZjs = CreateFileW(zjsPath, GENERIC_WRITE, FILE_SHARE_READ, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hZjs == INVALID_HANDLE_VALUE) {
        log_msg("ERROR: create ZJS failed (%lu)", GetLastError());
        CloseHandle(hPbm);
        DeleteFileW(pbmPath);
        return FALSE;
    }

    swprintf_s(cmd, 2048, L"\"%s\" -z1 -P -L0 -p9 -r600x600", fooExe);
    BOOL ok = run_process_wait(cmd, hPbm, hZjs, &exitCode);
    CloseHandle(hPbm);
    CloseHandle(hZjs);
    DeleteFileW(pbmPath);

    if (!ok || exitCode != 0) {
        log_msg("ERROR: foo2zjs failed (exit=%lu)", exitCode);
        return FALSE;
    }

    ULONGLONG zjsSz = 0;
    if (!get_file_size_u64(zjsPath, &zjsSz) || zjsSz == 0) {
        log_msg("ERROR: ZJS output empty");
        return FALSE;
    }
    log_msg("Encoded ZjStream: %llu bytes", zjsSz);
    return TRUE;
}

static BOOL send_zjs_to_printer(const wchar_t *zjsPath) {
    wchar_t devPath[1024];
    if (!find_hp1020_usb_path(devPath, 1024)) {
        log_msg("ERROR: HP LaserJet 1020 (VID_03F0&PID_2B17) not connected via USB");
        return FALSE;
    }

    int fwRes = ensure_firmware(devPath, FALSE);
    if (fwRes < 0) {
        return FALSE;
    }
    if (fwRes > 0) {
        /* Re-enumerate device path after firmware reboot */
        find_hp1020_usb_path(devPath, 1024);
    }

    HANDLE hDev = CreateFileW(devPath, GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hDev == INVALID_HANDLE_VALUE) {
        log_msg("ERROR: CreateFileW(USB) for print failed (%lu)", GetLastError());
        return FALSE;
    }

    ULONGLONG sent = 0;
    BOOL ok = write_file_to_handle(hDev, zjsPath, &sent);
    CloseHandle(hDev);
    if (ok) {
        log_msg("Print job sent to HP LaserJet 1020 (%llu bytes)", sent);
    }
    return ok;
}

static void handle_client(SOCKET cs) {
    DWORD rcvTimeout = 30000;
    setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rcvTimeout, sizeof(rcvTimeout));

    LONG jobId = InterlockedIncrement(&g_JobCounter);
    CreateDirectoryW(DATA_DIR_W, NULL);
    wchar_t pdfPath[MAX_PATH], zjsPath[MAX_PATH];
    swprintf_s(pdfPath, MAX_PATH, L"%s\\job_%ld.pdf", DATA_DIR_W, jobId);
    swprintf_s(zjsPath, MAX_PATH, L"%s\\job_%ld.zjs", DATA_DIR_W, jobId);

    HANDLE hf = CreateFileW(pdfPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        log_msg("ERROR: cannot create temp PDF (%lu)", GetLastError());
        return;
    }

    unsigned char *buf = (unsigned char *)malloc(IO_CHUNK_BYTES);
    ULONGLONG total = 0;
    if (buf) {
        for (;;) {
            int n = recv(cs, (char *)buf, (int)IO_CHUNK_BYTES, 0);
            if (n <= 0) break;
            DWORD wr = 0;
            WriteFile(hf, buf, (DWORD)n, &wr, NULL);
            total += (ULONGLONG)n;
        }
        free(buf);
    }
    CloseHandle(hf);

    if (total == 0) {
        DeleteFileW(pdfPath);
        return;
    }

    log_msg("Received print job #%ld (%llu bytes)", jobId, total);
    if (convert_pdf_to_zjs(pdfPath, zjsPath)) {
        (void)send_zjs_to_printer(zjsPath);
    }
    DeleteFileW(pdfPath);
    DeleteFileW(zjsPath);
}

static DWORD run_server(HANDLE stopEvent) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        log_msg("ERROR: WSAStartup failed");
        return 1;
    }

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        log_msg("ERROR: socket() failed (%d)", WSAGetLastError());
        WSACleanup();
        return 1;
    }

    int opt = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(LISTEN_PORT);
    inet_pton(AF_INET, LISTEN_HOST, &addr.sin_addr);

    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) {
        log_msg("ERROR: bind(%s:%d) failed (%d)", LISTEN_HOST, LISTEN_PORT, WSAGetLastError());
        closesocket(ls);
        WSACleanup();
        return 1;
    }

    if (listen(ls, 8) == SOCKET_ERROR) {
        log_msg("ERROR: listen() failed (%d)", WSAGetLastError());
        closesocket(ls);
        WSACleanup();
        return 1;
    }

    log_msg("HP1020Bridge listening on %s:%d", LISTEN_HOST, LISTEN_PORT);

    while (WaitForSingleObject(stopEvent, 0) != WAIT_OBJECT_0) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ls, &rfds);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 500000;
        int rc = select(0, &rfds, NULL, NULL, &tv);
        if (rc > 0 && FD_ISSET(ls, &rfds)) {
            SOCKET cs = accept(ls, NULL, NULL);
            if (cs != INVALID_SOCKET) {
                handle_client(cs);
                closesocket(cs);
            }
        }
    }

    closesocket(ls);
    WSACleanup();
    log_msg("HP1020Bridge stopped");
    return 0;
}

static void WINAPI svc_ctrl_handler(DWORD ctrl) {
    if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
        g_SvcStatus.dwCurrentState = SERVICE_STOP_PENDING;
        SetServiceStatus(g_SvcHandle, &g_SvcStatus);
        if (g_StopEvent) SetEvent(g_StopEvent);
    }
}

static void WINAPI svc_main(DWORD argc, LPWSTR *argv) {
    (void)argc;
    (void)argv;
    g_SvcHandle = RegisterServiceCtrlHandlerW(SERVICE_NAME_W, svc_ctrl_handler);
    if (!g_SvcHandle) return;

    memset(&g_SvcStatus, 0, sizeof(g_SvcStatus));
    g_SvcStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_SvcStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    g_SvcStatus.dwCurrentState = SERVICE_START_PENDING;
    SetServiceStatus(g_SvcHandle, &g_SvcStatus);

    g_StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_SvcStatus.dwCurrentState = SERVICE_RUNNING;
    SetServiceStatus(g_SvcHandle, &g_SvcStatus);

    run_server(g_StopEvent);

    CloseHandle(g_StopEvent);
    g_StopEvent = NULL;
    g_SvcStatus.dwCurrentState = SERVICE_STOPPED;
    SetServiceStatus(g_SvcHandle, &g_SvcStatus);
}

static BOOL WINAPI console_ctrl_handler(DWORD ctrl) {
    if (ctrl == CTRL_C_EVENT || ctrl == CTRL_BREAK_EVENT || ctrl == CTRL_CLOSE_EVENT) {
        if (g_StopEvent) SetEvent(g_StopEvent);
        return TRUE;
    }
    return FALSE;
}

int wmain(int argc, wchar_t *argv[]) {
    InitializeCriticalSection(&g_LogLock);
    init_exe_dir();

    if (argc >= 2) {
        g_LogToStdout = TRUE;
        if (wcscmp(argv[1], L"--test-usb") == 0) {
            wchar_t devPath[1024];
            if (!find_hp1020_usb_path(devPath, 1024)) {
                printf("STATUS: HP LaserJet 1020 (VID_03F0&PID_2B17) not detected on USB\n");
                return 2;
            }
            wprintf(L"FOUND: %s\n", devPath);
            HANDLE h = CreateFileW(devPath, GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (h == INVALID_HANDLE_VALUE) {
                printf("ERROR: cannot open USB handle (%lu)\n", GetLastError());
                return 3;
            }
            char idStr[1024];
            if (query_ieee1284_id(h, idStr, sizeof(idStr))) {
                printf("1284_ID: %s\n", idStr);
                printf("FIRMWARE: %s\n", strstr(idStr, "FWVER:") ? "LOADED" : "MISSING");
            } else {
                printf("1284_ID: unavailable (%lu)\n", GetLastError());
            }
            CloseHandle(h);
            return 0;
        }
        if (wcscmp(argv[1], L"--upload-fw") == 0) {
            wchar_t devPath[1024];
            if (!find_hp1020_usb_path(devPath, 1024)) {
                printf("STATUS: HP LaserJet 1020 not detected on USB\n");
                return 2;
            }
            return (ensure_firmware(devPath, TRUE) >= 0) ? 0 : 1;
        }
        if (wcscmp(argv[1], L"--convert") == 0 && argc >= 4) {
            if (!convert_pdf_to_zjs(argv[2], argv[3])) {
                return 1;
            }
            HANDLE hf = CreateFileW(argv[3], GENERIC_READ, FILE_SHARE_READ, NULL,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (hf != INVALID_HANDLE_VALUE) {
                unsigned char hdr[4] = { 0 };
                DWORD rd = 0;
                ReadFile(hf, hdr, 4, &rd, NULL);
                LARGE_INTEGER sz;
                GetFileSizeEx(hf, &sz);
                CloseHandle(hf);
                printf("OK: %lld bytes | magic=%02X %02X %02X %02X (%c%c%c%c)\n",
                       sz.QuadPart, hdr[0], hdr[1], hdr[2], hdr[3],
                       (hdr[0] >= 32 && hdr[0] < 127) ? hdr[0] : '.',
                       (hdr[1] >= 32 && hdr[1] < 127) ? hdr[1] : '.',
                       (hdr[2] >= 32 && hdr[2] < 127) ? hdr[2] : '.',
                       (hdr[3] >= 32 && hdr[3] < 127) ? hdr[3] : '.');
            }
            return 0;
        }
        if (wcscmp(argv[1], L"--console") == 0) {
            g_StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
            SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
            DWORD rc = run_server(g_StopEvent);
            CloseHandle(g_StopEvent);
            return (int)rc;
        }
        printf("Usage: hp1020-bridge.exe [--console | --test-usb | --upload-fw | --convert <in.pdf> <out.zjs>]\n");
        return 0;
    }

    SERVICE_TABLE_ENTRYW table[] = {
        { (LPWSTR)SERVICE_NAME_W, svc_main },
        { NULL, NULL }
    };
    if (!StartServiceCtrlDispatcherW(table)) {
        DWORD err = GetLastError();
        if (err == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            printf("HP1020Bridge: run as a Windows service or pass --console / --test-usb / --upload-fw / --convert\n");
            return 0;
        }
        return (int)err;
    }
    return 0;
}
