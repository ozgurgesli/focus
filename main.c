/*
 * focus - reports the foreground application to an MQTT broker.
 *
 * Event driven: sleeps in GetMessage() and only wakes on
 *   - a foreground window change (restarts the settle timer),
 *   - the settle timer (reports the app if it changed),
 *   - the network timer (keepalive / reconnect),
 *   - sleep/resume and shutdown notifications.
 *
 * Lives in the system tray (menu: Show log, Check for updates, About, Close).
 *
 * MQTT 3.1.1, QoS 0, publish only. The client is built in (a few packet
 * types are all we need), so there are no extra libraries or threads.
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <stdarg.h>
#include <winhttp.h>

#define TIMER_SETTLE 1
#define TIMER_NET    2
#define NET_TICK_MS  30000
#define KEEPALIVE_S  120
#define PKT_MAX      4096
#define LOG_LINES    50             /* in-memory log, shown from the tray */
#define LOG_LINE_MAX 300
#define WM_TRAY      (WM_APP + 1)
#define ID_ABOUT     1
#define ID_CLOSE     2
#define ID_LOG       3
#define ID_UPDATE    4
#define WM_UPDATE    (WM_APP + 2)

#ifndef FOCUS_VERSION
#define FOCUS_VERSION "dev"          /* release builds pass -DFOCUS_VERSION="1.2" */
#endif
#define UPDATE_REPO  "ozgurgesli/focus"

/* ---------- configuration ---------- */

static WCHAR ini_path[MAX_PATH];
static HANDLE app_mutex;
static volatile LONG update_busy;
static void update_check(void);
static void update_result(int r);
static char  cfg_host[256];
static char  cfg_port[8];
static char  cfg_user[128];
static char  cfg_pass[128];
static char  cfg_topic[200];
static char  cfg_status_topic[220];
static char  cfg_client_id[64];
static UINT  cfg_settle_ms;
static DWORD cfg_idle_ms;

static const char DEFAULT_INI[] =
    "; focus.exe settings. Lines starting with ; are comments.\r\n"
    "; Keep comments on their own line: Windows does not strip them after values.\r\n"
    "\r\n"
    "[mqtt]\r\n"
    "host = hab.gesli.net\r\n"
    "port = 1883\r\n"
    "; Best practice: a Mosquitto user of its own that may only publish to ggpc/#\r\n"
    "username = focus\r\n"
    "password = CHANGEME\r\n"
    "; State is published (retained) here as JSON.\r\n"
    "; online/offline is published (retained) on <topic>/status.\r\n"
    "topic = ggpc/activity/focus\r\n"
    "\r\n"
    "[general]\r\n"
    "; An app must stay in front this many seconds before it is reported.\r\n"
    "settle_seconds = 60\r\n"
    "; No keyboard/mouse input for this many seconds = idle.\r\n"
    "; A fullscreen app (game, video) is never reported as idle.\r\n"
    "idle_seconds = 300\r\n";

/* ---------- log: last LOG_LINES events in memory, nothing on disk ---------- */

static char log_buf[LOG_LINES][LOG_LINE_MAX];
static int  log_next, log_count;
static void log_window_refresh(void);

static void log_write(const char *a, const char *b)
{
    SYSTEMTIME t;
    char *line = log_buf[log_next];
    int n;

    OutputDebugStringA("focus: "); OutputDebugStringA(a); if (b) OutputDebugStringA(b); OutputDebugStringA("\n");

    GetLocalTime(&t);
    n = wsprintfA(line, "%02u-%02u %02u:%02u:%02u  ", t.wDay, t.wMonth, t.wHour, t.wMinute, t.wSecond);
    lstrcpynA(line + n, a, LOG_LINE_MAX - n);
    n = lstrlenA(line);
    if (b) lstrcpynA(line + n, b, LOG_LINE_MAX - n);
    n = lstrlenA(line);
    if (n == LOG_LINE_MAX - 1) {                 /* truncated: mark it, without splitting a UTF-8 character */
        n = LOG_LINE_MAX - 4;
        while (n > 0 && ((unsigned char)line[n] & 0xC0) == 0x80) n--;
        lstrcpyA(line + n, "...");
    }

    log_next = (log_next + 1) % LOG_LINES;
    if (log_count < LOG_LINES) log_count++;
    log_window_refresh();
}

static void logfmt(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    wvsprintfA(buf, fmt, ap);
    va_end(ap);
    log_write(buf, NULL);
}

/* Connection failures repeat every retry; log each distinct one only once. */
static char last_fail[160];
static void log_fail(const char *msg)
{
    if (lstrcmpA(msg, last_fail) == 0) return;
    lstrcpynA(last_fail, msg, sizeof last_fail);
    log_write(msg, last_fail[0] ? "  (retrying every 30 s, repeats not logged)" : NULL);
}

static void ini_utf8(const WCHAR *sec, const WCHAR *key, const WCHAR *def, char *out, int outsz)
{
    WCHAR w[256];
    GetPrivateProfileStringW(sec, key, def, w, 256, ini_path);
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, outsz, NULL, NULL)) out[0] = 0;
}

/* Returns 0 if the program should exit. */
static int load_config(void)
{
    WCHAR *slash;
    DWORD n = GetModuleFileNameW(NULL, ini_path, MAX_PATH);
    if (!n || n >= MAX_PATH) return 0;
    slash = wcsrchr(ini_path, L'\\');
    if (!slash || (size_t)(slash - ini_path) + 10 >= MAX_PATH) return 0;
    lstrcpyW(slash + 1, L"focus.ini");

    if (GetFileAttributesW(ini_path) == INVALID_FILE_ATTRIBUTES) {
        HANDLE f = CreateFileW(ini_path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD written;
        if (f != INVALID_HANDLE_VALUE) {
            WriteFile(f, DEFAULT_INI, sizeof(DEFAULT_INI) - 1, &written, NULL);
            CloseHandle(f);
            MessageBoxW(NULL,
                L"A default focus.ini was created next to focus.exe.\n\n"
                L"Put your MQTT password and settings in it, then start focus again.",
                L"focus", MB_OK | MB_ICONINFORMATION);
        } else {
            MessageBoxW(NULL, L"Could not create focus.ini next to focus.exe.", L"focus", MB_OK | MB_ICONERROR);
        }
        return 0;
    }

    ini_utf8(L"mqtt", L"host", L"", cfg_host, sizeof cfg_host);
    ini_utf8(L"mqtt", L"port", L"1883", cfg_port, sizeof cfg_port);
    ini_utf8(L"mqtt", L"username", L"", cfg_user, sizeof cfg_user);
    ini_utf8(L"mqtt", L"password", L"", cfg_pass, sizeof cfg_pass);
    ini_utf8(L"mqtt", L"topic", L"ggpc/activity/focus", cfg_topic, sizeof cfg_topic);
    wsprintfA(cfg_status_topic, "%s/status", cfg_topic);

    cfg_settle_ms = GetPrivateProfileIntW(L"general", L"settle_seconds", 60, ini_path);
    cfg_idle_ms   = GetPrivateProfileIntW(L"general", L"idle_seconds", 300, ini_path);
    if (cfg_settle_ms < 1) cfg_settle_ms = 1;
    if (cfg_settle_ms > 3600) cfg_settle_ms = 3600;
    cfg_settle_ms *= 1000;
    cfg_idle_ms *= 1000;

    if (!cfg_host[0] || lstrcmpA(cfg_pass, "CHANGEME") == 0) {
        MessageBoxW(NULL,
            L"focus.ini still needs your settings.\n\n"
            L"Put your MQTT host and password in focus.ini (next to focus.exe), then start focus again.",
            L"focus", MB_OK | MB_ICONINFORMATION);
        return 0;
    }

    {
        char pc[MAX_COMPUTERNAME_LENGTH + 1];
        DWORD len = sizeof pc;
        if (!GetComputerNameA(pc, &len)) lstrcpyA(pc, "pc");
        wsprintfA(cfg_client_id, "focus-%s", pc);
    }
    logfmt("focus %s started", FOCUS_VERSION);
    logfmt("broker %s:%s as '%s', settle %u s, idle %u s",
         cfg_host, cfg_port, cfg_user, cfg_settle_ms / 1000, cfg_idle_ms / 1000);
    return 1;
}

/* ---------- minimal MQTT client ---------- */

static SOCKET sock = INVALID_SOCKET;
static int    awaiting_pong;
static DWORD  last_tx_tick;

static int put_str(unsigned char *p, const char *s, int len)
{
    p[0] = (unsigned char)(len >> 8);
    p[1] = (unsigned char)(len & 0xff);
    CopyMemory(p + 2, s, len);
    return len + 2;
}

/* Prefix body[0..len) with a fixed header; body must start at buf+5. */
static int finish_packet(unsigned char *buf, unsigned char type, int len, unsigned char **start)
{
    unsigned char hdr[5];
    int h = 0, rem = len, i;
    hdr[h++] = type;
    do {
        unsigned char b = rem % 128;
        rem /= 128;
        if (rem) b |= 0x80;
        hdr[h++] = b;
    } while (rem);
    *start = buf + 5 - h;
    for (i = 0; i < h; i++) (*start)[i] = hdr[i];
    return len + h;
}

static void net_close(void)
{
    if (sock != INVALID_SOCKET) {
        closesocket(sock);
        sock = INVALID_SOCKET;
    }
    awaiting_pong = 0;
}

static int send_all(const unsigned char *p, int len)
{
    while (len > 0) {
        int n = send(sock, (const char *)p, len, 0);
        if (n <= 0) { log_write("connection lost (send failed), reconnecting", NULL); net_close(); return 0; }
        p += n;
        len -= n;
    }
    last_tx_tick = GetTickCount();
    return 1;
}

static int mqtt_publish(const char *topic, const char *payload, int retain)
{
    unsigned char buf[PKT_MAX], *start;
    int tl = lstrlenA(topic), pl = lstrlenA(payload), len;
    if (sock == INVALID_SOCKET) return 0;
    if (5 + 2 + tl + pl > PKT_MAX) return 0;
    len = put_str(buf + 5, topic, tl);
    CopyMemory(buf + 5 + len, payload, pl);
    len = finish_packet(buf, retain ? 0x31 : 0x30, len + pl, &start);
    return send_all(start, len);
}

static int tcp_connect(void)
{
    struct addrinfo hints, *res = NULL, *ai;
    ZeroMemory(&hints, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(cfg_host, cfg_port, &hints, &res) != 0) {
        char m[160];
        wsprintfA(m, "cannot resolve %s (network down or DNS error %d)", cfg_host, WSAGetLastError());
        log_fail(m);
        return 0;
    }

    for (ai = res; ai; ai = ai->ai_next) {
        u_long nb = 1;
        fd_set wf, ef;
        struct timeval tv = { 5, 0 };
        SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET) continue;

        /* connect with a 5 s timeout instead of Windows' ~20 s */
        ioctlsocket(s, FIONBIO, &nb);
        connect(s, ai->ai_addr, (int)ai->ai_addrlen);
        FD_ZERO(&wf); FD_SET(s, &wf);
        FD_ZERO(&ef); FD_SET(s, &ef);
        if (select(0, NULL, &wf, &ef, &tv) == 1 && FD_ISSET(s, &wf)) {
            DWORD to = 5000;
            int err = 0, el = sizeof err;
            if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &el) != 0 || err != 0) { closesocket(s); continue; }
            nb = 0;
            ioctlsocket(s, FIONBIO, &nb);
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof to);
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&to, sizeof to);
            sock = s;
            break;
        }
        closesocket(s);
    }
    freeaddrinfo(res);
    if (sock == INVALID_SOCKET) {
        char m[160];
        wsprintfA(m, "cannot reach %s:%s (no answer within 5 s, or connection refused)", cfg_host, cfg_port);
        log_fail(m);
        return 0;
    }
    return 1;
}

static int mqtt_connect(void)
{
    unsigned char buf[PKT_MAX], *start, *p = buf + 5, ack[4];
    unsigned char flags = 0x02 | 0x04 | 0x20; /* clean session, will, will retain */
    int len, got = 0;

    if (!tcp_connect()) return 0;

    if (cfg_user[0]) flags |= 0x80;
    if (cfg_pass[0]) flags |= 0x40;

    p += put_str(p, "MQTT", 4);
    *p++ = 4;               /* protocol level 3.1.1 */
    *p++ = flags;
    *p++ = KEEPALIVE_S >> 8;
    *p++ = KEEPALIVE_S & 0xff;
    p += put_str(p, cfg_client_id, lstrlenA(cfg_client_id));
    p += put_str(p, cfg_status_topic, lstrlenA(cfg_status_topic));
    p += put_str(p, "offline", 7);
    if (cfg_user[0]) p += put_str(p, cfg_user, lstrlenA(cfg_user));
    if (cfg_pass[0]) p += put_str(p, cfg_pass, lstrlenA(cfg_pass));

    len = finish_packet(buf, 0x10, (int)(p - (buf + 5)), &start);
    if (!send_all(start, len)) return 0;

    while (got < 4) {
        int n = recv(sock, (char *)ack + got, 4 - got, 0);
        if (n <= 0) { log_fail("connected, but the broker did not answer the login"); net_close(); return 0; }
        got += n;
    }
    if (ack[0] != 0x20 || ack[3] != 0) {
        static const char *why[] = { "", "protocol version", "client id rejected", "server unavailable",
                                     "bad username or password", "not authorized (check username/password)" };
        char m[160];
        wsprintfA(m, "broker refused the login: %s", (ack[0] == 0x20 && ack[3] <= 5) ? why[ack[3]] : "unexpected reply");
        log_fail(m);
        net_close();
        return 0;
    }

    last_fail[0] = 0;
    logfmt("connected to %s:%s", cfg_host, cfg_port);
    return mqtt_publish(cfg_status_topic, "online", 1);
}

/* Called every NET_TICK_MS: keepalive, dead-connection detection. */
static void mqtt_service(void)
{
    u_long avail = 0;
    if (sock == INVALID_SOCKET) return;

    /* The broker only ever sends us PINGRESP; any bytes mean it is alive. */
    if (ioctlsocket(sock, FIONREAD, &avail) == 0 && avail > 0) {
        char tmp[64];
        while (avail > 0) {
            int n = recv(sock, tmp, avail > sizeof tmp ? (int)sizeof tmp : (int)avail, 0);
            if (n <= 0) { net_close(); return; }
            avail -= n;
        }
        awaiting_pong = 0;
    }

    if (awaiting_pong) { log_write("connection lost (no keepalive reply), reconnecting", NULL); net_close(); return; }

    if (GetTickCount() - last_tx_tick >= (KEEPALIVE_S / 2) * 1000) {
        static const unsigned char ping[2] = { 0xC0, 0x00 };
        if (send_all(ping, 2)) awaiting_pong = 1;
    }
}

static void mqtt_goodbye(void)
{
    static const unsigned char disc[2] = { 0xE0, 0x00 };
    if (sock == INVALID_SOCKET) return;
    mqtt_publish(cfg_status_topic, "offline", 1);
    if (sock != INVALID_SOCKET) send_all(disc, 2);
    net_close();
}

/* ---------- foreground app detection ---------- */

static char last_sent[PKT_MAX];

typedef struct { DWORD host_pid; DWORD pid; } uwp_find;

static BOOL CALLBACK find_uwp_child(HWND child, LPARAM lp)
{
    uwp_find *f = (uwp_find *)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(child, &pid);
    if (pid && pid != f->host_pid) { f->pid = pid; return FALSE; }
    return TRUE;
}

static int exe_of_pid(DWORD pid, WCHAR *out, DWORD outsz)
{
    WCHAR path[MAX_PATH];
    DWORD len = MAX_PATH;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    WCHAR *name;
    if (!h) return 0;
    if (!QueryFullProcessImageNameW(h, 0, path, &len)) { CloseHandle(h); return 0; }
    CloseHandle(h);
    name = wcsrchr(path, L'\\');
    lstrcpynW(out, name ? name + 1 : path, outsz);
    return 1;
}

static int is_fullscreen(HWND hwnd)
{
    RECT wr;
    MONITORINFO mi;
    HMONITOR mon;
    WCHAR cls[32];
    if (hwnd == GetDesktopWindow() || hwnd == GetShellWindow()) return 0;
    if (GetClassNameW(hwnd, cls, 32) && (!lstrcmpW(cls, L"WorkerW") || !lstrcmpW(cls, L"Progman"))) return 0;
    if (!GetWindowRect(hwnd, &wr)) return 0;
    mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(mon, &mi)) return 0;
    return wr.left <= mi.rcMonitor.left && wr.top <= mi.rcMonitor.top &&
           wr.right >= mi.rcMonitor.right && wr.bottom >= mi.rcMonitor.bottom;
}

/* Append s as a JSON string (with quotes) at *p, never past end. */
static void json_str(char **p, char *end, const WCHAR *ws)
{
    char u[2048];
    const char *s = u;
    if (!WideCharToMultiByte(CP_UTF8, 0, ws, -1, u, sizeof u, NULL, NULL)) u[0] = 0;
    if (*p < end) *(*p)++ = '"';
    for (; *s && *p + 7 < end; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { *(*p)++ = '\\'; *(*p)++ = c; }
        else if (c < 0x20) { wsprintfA(*p, "\\u%04x", c); *p += 6; }
        else *(*p)++ = c;
    }
    if (*p < end) *(*p)++ = '"';
}

static void build_state(char *out, int outsz)
{
    WCHAR app[MAX_PATH] = L"", title[512] = L"";
    HWND hwnd = GetForegroundWindow();
    LASTINPUTINFO lii;
    int full = 0, idle = 0;
    char *p = out, *end = out + outsz - 64;

    if (hwnd) {
        DWORD pid = 0;
        GetWindowTextW(hwnd, title, 512);
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid && exe_of_pid(pid, app, MAX_PATH) && lstrcmpiW(app, L"ApplicationFrameHost.exe") == 0) {
            /* Store apps: the frame belongs to a host; the real app is a child window. */
            uwp_find f = { pid, 0 };
            EnumChildWindows(hwnd, find_uwp_child, (LPARAM)&f);
            if (f.pid) exe_of_pid(f.pid, app, MAX_PATH);
        }
        if (!app[0]) GetClassNameW(hwnd, app, MAX_PATH);  /* protected process: fall back to class */
        full = is_fullscreen(hwnd);
    }
    if (!app[0]) lstrcpyW(app, L"none");

    lii.cbSize = sizeof lii;
    if (GetLastInputInfo(&lii) && GetTickCount() - lii.dwTime >= cfg_idle_ms) idle = !full;

    lstrcpyA(p, "{\"app\":"); p += lstrlenA(p);
    json_str(&p, end, app);
    lstrcpyA(p, ",\"title\":"); p += lstrlenA(p);
    json_str(&p, end, title);
    wsprintfA(p, ",\"idle\":%s,\"fullscreen\":%s}", idle ? "true" : "false", full ? "true" : "false");
}

/* Publish the current state if it differs from what was last sent (or if force). */
static void report(int force)
{
    char state[PKT_MAX - 300];
    build_state(state, sizeof state);
    if (!force && lstrcmpA(state, last_sent) == 0) return;
    if (sock == INVALID_SOCKET) return;          /* sent on reconnect instead */
    if (mqtt_publish(cfg_topic, state, 1)) {
        lstrcpyA(last_sent, state);
        log_write("sent ", state);
    }
}

static void reconnect(void)
{
    net_close();
    if (mqtt_connect()) report(1);
}

/* ---------- window / message loop ---------- */

static HWND main_wnd;
static UINT wm_taskbar_created;
static char tray_shown[160] = "\1";

static void tray(DWORD action)
{
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof nid);
    nid.cbSize = sizeof nid;
    nid.hWnd = main_wnd;
    nid.uID = 1;
    nid.uFlags = NIF_TIP;
    if (action == NIM_ADD) {
        nid.uFlags |= NIF_MESSAGE | NIF_ICON;
        nid.uCallbackMessage = WM_TRAY;
        nid.hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1));
        if (!nid.hIcon) nid.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    }
    if (sock != INVALID_SOCKET) lstrcpyW(nid.szTip, L"focus: connected");
    else {
        WCHAR w[160] = L"", tip[200];
        MultiByteToWideChar(CP_UTF8, 0, last_fail, -1, w, 160);
        wsprintfW(tip, L"focus: not connected%s%s", w[0] ? L"\n" : L"", w);
        lstrcpynW(nid.szTip, tip, sizeof nid.szTip / sizeof nid.szTip[0]);
    }
    Shell_NotifyIconW(action, &nid);
}

static void tray_balloon(const WCHAR *title, const WCHAR *text)
{
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof nid);
    nid.cbSize = sizeof nid;
    nid.hWnd = main_wnd;
    nid.uID = 1;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO;
    lstrcpynW(nid.szInfoTitle, title, sizeof nid.szInfoTitle / sizeof nid.szInfoTitle[0]);
    lstrcpynW(nid.szInfo, text, sizeof nid.szInfo / sizeof nid.szInfo[0]);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

/* Refresh the tray tooltip only when the connection state or failure reason changed. */
static void tray_status(void)
{
    char now[160];
    if (sock != INVALID_SOCKET) lstrcpyA(now, "connected");
    else lstrcpynA(now, last_fail, sizeof now);
    if (lstrcmpA(now, tray_shown) != 0) { lstrcpyA(tray_shown, now); tray(NIM_MODIFY); }
}

/* ---------- log window ---------- */

static HWND log_wnd, log_edit;
static HFONT log_font;

static void log_window_refresh(void)
{
    static WCHAR text[LOG_LINES * (LOG_LINE_MAX + 2)];
    WCHAR *p = text;
    int i, len;
    if (!log_edit) return;
    for (i = 0; i < log_count; i++) {
        const char *line = log_buf[(log_next - log_count + i + LOG_LINES) % LOG_LINES];
        int w = MultiByteToWideChar(CP_UTF8, 0, line, -1, p, LOG_LINE_MAX);
        if (w > 0) p += w - 1;
        *p++ = L'\r'; *p++ = L'\n';
    }
    *p = 0;
    SetWindowTextW(log_edit, text);
    len = GetWindowTextLengthW(log_edit);
    SendMessageW(log_edit, EM_SETSEL, len, len);
    SendMessageW(log_edit, EM_SCROLLCARET, 0, 0);
}

static LRESULT CALLBACK log_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        log_edit = CreateWindowExW(0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_AUTOHSCROLL,
            0, 0, 0, 0, h, NULL, GetModuleHandleW(NULL), NULL);
        if (!log_font) log_font = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY,
                                              FIXED_PITCH, L"Consolas");
        SendMessageW(log_edit, WM_SETFONT, (WPARAM)log_font, FALSE);
        log_window_refresh();
        return 0;
    case WM_SIZE:
        MoveWindow(log_edit, 0, 0, LOWORD(lp), HIWORD(lp), TRUE);
        return 0;
    case WM_DESTROY:
        log_edit = NULL;
        log_wnd = NULL;
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void show_log(void)
{
    if (!log_wnd) {
        WNDCLASSW wc;
        ZeroMemory(&wc, sizeof wc);
        wc.lpfnWndProc = log_proc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
        wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.lpszClassName = L"focus-log";
        RegisterClassW(&wc);           /* fails harmlessly if already registered */
        log_wnd = CreateWindowExW(0, wc.lpszClassName, L"focus log (last 50 events)", WS_OVERLAPPEDWINDOW,
                                  CW_USEDEFAULT, CW_USEDEFAULT, 900, 450, NULL, NULL, wc.hInstance, NULL);
        if (!log_wnd) return;
        ShowWindow(log_wnd, SW_SHOWNORMAL);
    }
    SetForegroundWindow(log_wnd);
}

static void show_menu(void)
{
    POINT pt;
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, ID_LOG, L"Show log");
    AppendMenuW(m, MF_STRING | (update_busy ? MF_GRAYED : 0), ID_UPDATE, L"Check for updates");
    AppendMenuW(m, MF_STRING, ID_ABOUT, L"About");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, ID_CLOSE, L"Close");
    GetCursorPos(&pt);
    SetForegroundWindow(main_wnd);   /* so the menu closes when clicking elsewhere */
    TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, main_wnd, NULL);
    PostMessageW(main_wnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

static void show_about(void)
{
    static int open;
    if (open) return;
    open = 1;
    MessageBoxW(main_wnd,
        L"Focus sends the window title of the foreground window to an MQTT server for screen time tracking.\n\n"
        L"Version " TEXT(FOCUS_VERSION) L"\n"
        L"Created by Ozgur Gesli, Dec 2026, Ankara",
        L"About focus", MB_OK | MB_ICONINFORMATION);
    open = 0;
}

/* ---------- update from GitHub Releases, only when asked from the tray ----------
 *
 * Check:    GET https://github.com/<repo>/releases/latest without following the redirect;
 *           the Location header ends in /releases/tag/<tag>.
 * Download: https://github.com/<repo>/releases/download/<tag>/focus.exe (redirects followed).
 * Install:  a running exe can be renamed but not overwritten, so focus.exe -> focus.exe.old,
 *           focus.exe.new -> focus.exe, start it with /updated, exit. The new copy deletes .old.
 * winhttp.dll is loaded only for this and unloaded afterwards.
 */

enum { UPD_LATEST = 1, UPD_AVAILABLE, UPD_NO_RELEASE, UPD_FAILED, UPD_DOWNLOADED, UPD_BAD_FILE };

static char  update_tag[64];
static char  update_err[128];

typedef HINTERNET (WINAPI *t_Open)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
typedef HINTERNET (WINAPI *t_Connect)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
typedef HINTERNET (WINAPI *t_OpenRequest)(HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR *, DWORD);
typedef BOOL (WINAPI *t_SetOption)(HINTERNET, DWORD, LPVOID, DWORD);
typedef BOOL (WINAPI *t_SetTimeouts)(HINTERNET, int, int, int, int);
typedef BOOL (WINAPI *t_SendRequest)(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
typedef BOOL (WINAPI *t_ReceiveResponse)(HINTERNET, LPVOID);
typedef BOOL (WINAPI *t_QueryHeaders)(HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
typedef BOOL (WINAPI *t_ReadData)(HINTERNET, LPVOID, DWORD, LPDWORD);
typedef BOOL (WINAPI *t_CloseHandle)(HINTERNET);

/* One HTTPS GET to github.com. Returns the HTTP status, or 0 on a network error (update_err set). */
static DWORD http_get(const WCHAR *path, int follow, WCHAR *location, DWORD locsz,
                      char *buf, DWORD bufsz, DWORD *got)
{
    HMODULE dll = LoadLibraryW(L"winhttp.dll");
    t_Open Open; t_Connect Connect; t_OpenRequest OpenRequest; t_SetOption SetOption;
    t_SetTimeouts SetTimeouts; t_SendRequest SendRequest; t_ReceiveResponse ReceiveResponse;
    t_QueryHeaders QueryHeaders; t_ReadData ReadData; t_CloseHandle Close;
    HINTERNET ses = NULL, con = NULL, req = NULL;
    DWORD status = 0, sz;

    if (got) *got = 0;
    if (!dll) { lstrcpyA(update_err, "winhttp.dll not available"); return 0; }
    Open            = (t_Open)(void *)GetProcAddress(dll, "WinHttpOpen");
    Connect         = (t_Connect)(void *)GetProcAddress(dll, "WinHttpConnect");
    OpenRequest     = (t_OpenRequest)(void *)GetProcAddress(dll, "WinHttpOpenRequest");
    SetOption       = (t_SetOption)(void *)GetProcAddress(dll, "WinHttpSetOption");
    SetTimeouts     = (t_SetTimeouts)(void *)GetProcAddress(dll, "WinHttpSetTimeouts");
    SendRequest     = (t_SendRequest)(void *)GetProcAddress(dll, "WinHttpSendRequest");
    ReceiveResponse = (t_ReceiveResponse)(void *)GetProcAddress(dll, "WinHttpReceiveResponse");
    QueryHeaders    = (t_QueryHeaders)(void *)GetProcAddress(dll, "WinHttpQueryHeaders");
    ReadData        = (t_ReadData)(void *)GetProcAddress(dll, "WinHttpReadData");
    Close           = (t_CloseHandle)(void *)GetProcAddress(dll, "WinHttpCloseHandle");
    if (!Open || !Connect || !OpenRequest || !SetOption || !SetTimeouts || !SendRequest ||
        !ReceiveResponse || !QueryHeaders || !ReadData || !Close) {
        lstrcpyA(update_err, "winhttp.dll is missing functions");
        FreeLibrary(dll);
        return 0;
    }

    ses = Open(L"focus-updater", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (ses) {
        SetTimeouts(ses, 10000, 10000, 15000, 30000);
        con = Connect(ses, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    }
    if (con) req = OpenRequest(con, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (req && !follow) {
        DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        SetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof never);
    }
    if (req && SendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        ReceiveResponse(req, NULL)) {
        sz = sizeof status;
        QueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                     &status, &sz, WINHTTP_NO_HEADER_INDEX);
        if (location) {
            sz = locsz * sizeof(WCHAR);
            if (!QueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, location, &sz,
                              WINHTTP_NO_HEADER_INDEX))
                location[0] = 0;
        }
        if (buf && status == 200) {
            DWORD n;
            for (;;) {
                if (*got >= bufsz) { status = 413; break; }           /* larger than we accept */
                if (!ReadData(req, buf + *got, bufsz - *got, &n)) { status = 0; break; }
                if (n == 0) break;
                *got += n;
            }
        }
        if (!status) wsprintfA(update_err, "download interrupted (error %lu)", GetLastError());
    } else {
        wsprintfA(update_err, "could not reach github.com (error %lu)", GetLastError());
    }
    if (req) Close(req);
    if (con) Close(con);
    if (ses) Close(ses);
    FreeLibrary(dll);
    return status;
}

/* "v1.2.3" / "1.2" -> comparable number; anything else (e.g. "dev-abc1234") -> 0. */
static unsigned long long version_value(const char *v)
{
    unsigned long long r = 0;
    int part;
    if (*v == 'v' || *v == 'V') v++;
    if (*v < '0' || *v > '9') return 0;
    for (part = 0; part < 3; part++) {
        unsigned long n = 0;
        while (*v >= '0' && *v <= '9') n = n * 10 + (*v++ - '0');
        r = r * 100000 + (n > 99999 ? 99999 : n);
        if (*v == '.') v++;
    }
    return r;
}

static void exe_paths(WCHAR *exe, WCHAR *old_exe, WCHAR *new_exe)
{
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    wsprintfW(old_exe, L"%s.old", exe);
    wsprintfW(new_exe, L"%s.new", exe);
}

static DWORD WINAPI update_check_thread(LPVOID unused)
{
    WCHAR loc[512];
    const WCHAR *t;
    int r;
    DWORD st;
    (void)unused;

    st = http_get(L"/" TEXT(UPDATE_REPO) L"/releases/latest", 0, loc, 512, NULL, 0, NULL);
    t = (st >= 300 && st < 400) ? wcsstr(loc, L"/releases/tag/") : NULL;
    if (!st) r = UPD_FAILED;
    else if (!t) r = UPD_NO_RELEASE;
    else {
        WideCharToMultiByte(CP_UTF8, 0, t + 14, -1, update_tag, sizeof update_tag, NULL, NULL);
        r = version_value(update_tag) > version_value(FOCUS_VERSION) ? UPD_AVAILABLE : UPD_LATEST;
    }
    PostMessageW(main_wnd, WM_UPDATE, r, 0);
    return 0;
}

static DWORD WINAPI update_download_thread(LPVOID unused)
{
    WCHAR path[256], tag[64], exe[MAX_PATH], old_exe[MAX_PATH + 8], new_exe[MAX_PATH + 8];
    const DWORD max = 8 * 1024 * 1024;
    char *buf = VirtualAlloc(NULL, max, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    DWORD got = 0, st, e_lfanew, w;
    int r = UPD_FAILED;
    (void)unused;

    if (buf) {
        MultiByteToWideChar(CP_UTF8, 0, update_tag, -1, tag, 64);
        wsprintfW(path, L"/" TEXT(UPDATE_REPO) L"/releases/download/%s/focus.exe", tag);
        st = http_get(path, 1, NULL, 0, buf, max, &got);
        if (st == 200) {
            /* Must look like a real Windows program: MZ header pointing at a PE header. */
            e_lfanew = got >= 0x40 ? *(DWORD *)(buf + 0x3C) : 0;
            if (got < 10 * 1024 || buf[0] != 'M' || buf[1] != 'Z' || e_lfanew > got - 4 ||
                lstrcmpA(buf + e_lfanew, "PE") != 0 || buf[e_lfanew + 2] || buf[e_lfanew + 3]) {
                r = UPD_BAD_FILE;
            } else {
                HANDLE f;
                exe_paths(exe, old_exe, new_exe);
                f = CreateFileW(new_exe, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
                if (f != INVALID_HANDLE_VALUE) {
                    BOOL ok = WriteFile(f, buf, got, &w, NULL) && w == got;
                    CloseHandle(f);
                    if (ok) r = UPD_DOWNLOADED;
                    else { DeleteFileW(new_exe); lstrcpyA(update_err, "could not write focus.exe.new"); }
                } else {
                    lstrcpyA(update_err, "could not write next to focus.exe (folder not writable?)");
                }
            }
        } else if (st) {
            wsprintfA(update_err, "GitHub answered %lu for focus.exe in release %s", st, update_tag);
        }
        VirtualFree(buf, 0, MEM_RELEASE);
    } else {
        lstrcpyA(update_err, "out of memory");
    }
    PostMessageW(main_wnd, WM_UPDATE, r, 0);
    return 0;
}

static void update_check(void)
{
    HANDLE t;
    if (InterlockedExchange(&update_busy, 1)) return;
    log_write("checking GitHub for a newer version", NULL);
    t = CreateThread(NULL, 0, update_check_thread, NULL, 0, NULL);
    if (t) CloseHandle(t); else update_busy = 0;
}

static void update_install(void)
{
    WCHAR exe[MAX_PATH], old_exe[MAX_PATH + 8], new_exe[MAX_PATH + 8], cmdline[MAX_PATH + 64];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;

    exe_paths(exe, old_exe, new_exe);
    DeleteFileW(old_exe);
    if (!MoveFileExW(exe, old_exe, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(new_exe);
        log_write("update failed: could not rename focus.exe", NULL);
        MessageBoxW(main_wnd, L"Could not replace focus.exe (is the folder read-only?). Nothing was changed.",
                    L"focus update", MB_OK | MB_ICONWARNING);
        return;
    }
    if (!MoveFileExW(new_exe, exe, 0)) {
        MoveFileExW(old_exe, exe, 0);                     /* put the current version back */
        DeleteFileW(new_exe);
        log_write("update failed: could not move the new version into place", NULL);
        MessageBoxW(main_wnd, L"Could not put the new version in place. Nothing was changed.",
                    L"focus update", MB_OK | MB_ICONWARNING);
        return;
    }

    logfmt("installed %s, restarting", update_tag);
    mqtt_goodbye();
    tray(NIM_DELETE);
    CloseHandle(app_mutex);
    app_mutex = NULL;

    wsprintfW(cmdline, L"\"%s\" /updated " TEXT(FOCUS_VERSION), exe);
    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    if (CreateProcessW(exe, cmdline, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        MessageBoxW(NULL, L"focus was updated but could not restart itself. Please start focus.exe again.",
                    L"focus update", MB_OK | MB_ICONINFORMATION);
    }
    DestroyWindow(main_wnd);                              /* ends the message loop */
}

static void update_result(int r)
{
    WCHAR msg[400], tag[64], err[128];
    MultiByteToWideChar(CP_UTF8, 0, update_tag, -1, tag, 64);
    MultiByteToWideChar(CP_UTF8, 0, update_err, -1, err, 128);

    switch (r) {
    case UPD_AVAILABLE:
        logfmt("version %s is available", update_tag);
        wsprintfW(msg, L"Version %s is available (you have " TEXT(FOCUS_VERSION) L").\n\n"
                       L"Update now? focus will restart.", tag);
        if (MessageBoxW(main_wnd, msg, L"focus update", MB_YESNO | MB_ICONQUESTION) == IDYES) {
            HANDLE t;
            logfmt("downloading %s", update_tag);
            t = CreateThread(NULL, 0, update_download_thread, NULL, 0, NULL);
            if (t) { CloseHandle(t); return; }            /* stays busy until the download finishes */
        }
        break;
    case UPD_LATEST:
        log_write("already up to date", NULL);
        MessageBoxW(main_wnd, L"You have the latest version (" TEXT(FOCUS_VERSION) L").",
                    L"focus update", MB_OK | MB_ICONINFORMATION);
        break;
    case UPD_NO_RELEASE:
        log_write("no release published on GitHub yet", NULL);
        MessageBoxW(main_wnd, L"No release has been published on GitHub yet.", L"focus update", MB_OK | MB_ICONINFORMATION);
        break;
    case UPD_DOWNLOADED:
        update_install();
        break;
    case UPD_BAD_FILE:
        log_write("update rejected: the download is not a valid program", NULL);
        MessageBoxW(main_wnd, L"The downloaded file doesn't look like a valid program. Nothing was changed.",
                    L"focus update", MB_OK | MB_ICONWARNING);
        break;
    default:
        log_write("update failed: ", update_err);
        wsprintfW(msg, L"Update check failed: %s.", err);
        MessageBoxW(main_wnd, msg, L"focus update", MB_OK | MB_ICONWARNING);
        break;
    }
    update_busy = 0;
}

/* At start: remove what an update left behind. Right after an update the old copy
   may still be exiting, so keep trying for a few seconds. */
static void update_cleanup(int just_updated)
{
    WCHAR exe[MAX_PATH], old_exe[MAX_PATH + 8], new_exe[MAX_PATH + 8];
    int i;
    exe_paths(exe, old_exe, new_exe);
    DeleteFileW(new_exe);
    for (i = 0; i < (just_updated ? 40 : 1); i++) {
        if (DeleteFileW(old_exe) || GetLastError() == ERROR_FILE_NOT_FOUND) break;
        Sleep(250);
    }
}

static void CALLBACK on_foreground(HWINEVENTHOOK hook, DWORD ev, HWND hwnd, LONG obj, LONG child, DWORD th, DWORD t)
{
    WCHAR exe[MAX_PATH] = L"?";
    char u[MAX_PATH * 3];
    DWORD pid = 0;
    (void)hook; (void)ev; (void)obj; (void)child; (void)th; (void)t;
    if (hwnd) GetWindowThreadProcessId(hwnd, &pid);
    if (pid) exe_of_pid(pid, exe, MAX_PATH);
    if (WideCharToMultiByte(CP_UTF8, 0, exe, -1, u, sizeof u, NULL, NULL))
        log_write("switched to ", u);
    /* Restart the settle timer: quick alt-tabs never get reported. */
    SetTimer(main_wnd, TIMER_SETTLE, cfg_settle_ms, NULL);
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_TIMER:
        if (wp == TIMER_SETTLE) report(0);
        else if (wp == TIMER_NET) {
            if (sock == INVALID_SOCKET) reconnect();
            else mqtt_service();
        }
        tray_status();
        return 0;
    case WM_TRAY:
        if (lp == WM_RBUTTONUP || lp == WM_LBUTTONUP) show_menu();
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == ID_ABOUT) show_about();
        else if (LOWORD(wp) == ID_LOG) show_log();
        else if (LOWORD(wp) == ID_UPDATE) update_check();
        else if (LOWORD(wp) == ID_CLOSE) { log_write("closed from the tray menu", NULL); DestroyWindow(h); }
        return 0;
    case WM_UPDATE:
        update_result((int)wp);
        return 0;
    case WM_DESTROY:
        tray(NIM_DELETE);
        PostQuitMessage(0);
        return 0;
    case WM_POWERBROADCAST:
        if (wp == PBT_APMSUSPEND) { log_write("going to sleep", NULL); mqtt_goodbye(); }
        else if (wp == PBT_APMRESUMEAUTOMATIC) { log_write("woke up, reconnecting", NULL); reconnect(); }
        tray_status();
        return TRUE;
    case WM_QUERYENDSESSION:
        return TRUE;
    case WM_ENDSESSION:
        if (wp) { log_write("Windows is shutting down", NULL); mqtt_goodbye(); }
        return 0;
    }
    if (msg == wm_taskbar_created && msg) {   /* Explorer restarted: put the icon back */
        tray(NIM_ADD);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
    WNDCLASSW wc;
    WSADATA wsa;
    MSG m;
    int updated = cmd && wcsstr(cmd, L"/updated") != NULL;
    int tries;
    (void)prev; (void)show;

    /* One copy only. Right after an update the old copy may still be exiting, so wait for it briefly. */
    for (tries = 0; ; tries++) {
        app_mutex = CreateMutexW(NULL, FALSE, L"Local\\focus-mqtt-reporter");
        if (GetLastError() != ERROR_ALREADY_EXISTS) break;
        CloseHandle(app_mutex);
        if (!updated || tries >= 40) return 0;          /* already running: the new copy just exits */
        Sleep(250);
    }
    update_cleanup(updated);

    if (!load_config()) return 0;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;

    /* Hidden top-level window: receives timers, sleep/resume and shutdown messages. */
    ZeroMemory(&wc, sizeof wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"focus-mqtt-reporter";
    RegisterClassW(&wc);
    main_wnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"focus", WS_POPUP,
                               0, 0, 0, 0, NULL, NULL, inst, NULL);
    if (!main_wnd) return 1;

    SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, NULL, on_foreground,
                    0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    wm_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    reconnect();                                     /* reports the current app right away */
    tray(NIM_ADD);
    tray_status();
    if (updated) {
        const WCHAR *from = wcsstr(cmd, L"/updated");
        char f[32] = "?";
        from += 8;
        while (*from == L' ') from++;
        WideCharToMultiByte(CP_UTF8, 0, from, -1, f, sizeof f, NULL, NULL);
        logfmt("updated from %s to %s", f, FOCUS_VERSION);
        tray_balloon(L"focus updated", L"Now running version " TEXT(FOCUS_VERSION) L".");
    }
    SetTimer(main_wnd, TIMER_SETTLE, cfg_settle_ms, NULL);
    SetTimer(main_wnd, TIMER_NET, NET_TICK_MS, NULL);

    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    mqtt_goodbye();
    WSACleanup();
    if (app_mutex) CloseHandle(app_mutex);
    return 0;
}
