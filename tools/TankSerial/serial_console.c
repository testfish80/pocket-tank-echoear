/* TankSerial - Pocket Tank / EchoEar 串口控制台 (Windows, Win32, 无依赖)
 * 单文件, MinGW 交叉编译: x86_64-w64-mingw32-gcc -O2 -mwindows -static -o TankSerial.exe serial_console.c
 * 串口 115200 8N1, 打开时不置 DTR/RTS (不复位芯片), 只收发文本命令。
 */
#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ID_COMBO_PORT   101
#define ID_COMBO_BAUD   102
#define ID_BTN_CONN     103
#define ID_TXT_STATUS   104
#define ID_EDIT_LOG     105
#define ID_EDIT_CMD     106
#define ID_BTN_SEND     107
#define ID_BTN_CLEAR    108
#define ID_BTN_SAVE     109
#define ID_EDIT_SSID    110
#define ID_EDIT_PASS    111
#define ID_BTN_WIFI_SET 112
#define ID_BTN_WIFI     113
#define ID_EDIT_TOKEN   114
#define ID_BTN_TOKEN    115
#define ID_EDIT_GIFT    116
#define ID_BTN_GIFT     117
#define ID_BTN_NEST     118
#define ID_BTN_FISHLIST 119
#define ID_EDIT_FISHIDX 120
#define ID_BTN_FISHSELL 121
#define ID_COMBO_ITEM   122
#define ID_BTN_ITEMSELL 123
#define ID_BTN_ITEMSHELVE 124
#define ID_BTN_ITEMUNSHELVE 125
#define ID_TXT_COINS    126
#define ID_BTN_COINS    127
#define ID_BTN_SHELFLIST 128
#define ID_EDIT_SHELFIDX 129
#define ID_BTN_SHELFSWAP 130

/* 快捷命令按钮: 低位 id, 高位保留; 用 200.. */
#define ID_CMD_BASE     200
#define WM_APP_LOG      (WM_APP + 1)

static HWND g_hwnd, g_log, g_cmd, g_port, g_baud, g_status;
static HWND g_ssid, g_pass, g_token;
static HWND g_coins;
static HANDLE g_comm = INVALID_HANDLE_VALUE;
static HANDLE g_thread = NULL;
static volatile BOOL g_stop = FALSE;
static HFONT g_font;

typedef struct { const wchar_t *label; const char *cmd; int id; } CmdBtn;
static const CmdBtn g_cmds[] = {
    { L"状态 state",        "state",      ID_CMD_BASE + 0 },
    { L"喂食 feed",         "feed",       ID_CMD_BASE + 1 },
    { L"设置向导 setup",    "setup",      ID_CMD_BASE + 2 },
    { L"设置界面 settings", "settings",   ID_CMD_BASE + 3 },
    { L"我的鱼缸 shelf",    "shelf",      ID_CMD_BASE + 4 },
    { L"解锁全部 unlock all", "unlock all", ID_CMD_BASE + 5 },
    { L"开关灯 light",      "light",      ID_CMD_BASE + 6 },
    { L"亮度 100",          "level 100",  ID_CMD_BASE + 7 },
    { L"亮度 60",           "level 60",   ID_CMD_BASE + 8 },
    { L"亮度 30",           "level 30",   ID_CMD_BASE + 9 },
    { L"画面 FULL",         "view full",  ID_CMD_BASE + 10 },
    { L"画面 FIT",          "view fit",   ID_CMD_BASE + 11 },
    { L"弹幕状态",          "danmaku status", ID_CMD_BASE + 12 },
    { L"已存网络 wifi",     "wifi",       ID_CMD_BASE + 13 },
    /* 加鱼 / 加物件 */
    { L"买小鱼 1",          "fry buy 0",  ID_CMD_BASE + 14 },
    { L"买小鱼 2",          "fry buy 1",  ID_CMD_BASE + 15 },
    { L"买小鱼 3",          "fry buy 2",  ID_CMD_BASE + 16 },
    { L"换一批小鱼",        "fry roll",   ID_CMD_BASE + 17 },
    { L"买 植物",           "buy plant",  ID_CMD_BASE + 18 },
    { L"买 蜗牛",           "buy snail",  ID_CMD_BASE + 19 },
    { L"买 城堡",           "buy castle", ID_CMD_BASE + 20 },
    { L"买 珊瑚",           "buy coral",  ID_CMD_BASE + 21 },
    { L"买 簇珊瑚",         "buy cluster", ID_CMD_BASE + 22 },
    { L"买 虾",             "buy shrimp", ID_CMD_BASE + 23 },
    { L"买 海胆",           "buy urchin", ID_CMD_BASE + 24 },
    { L"买 海马",           "buy seahorse", ID_CMD_BASE + 25 },
    { L"沙币 +500",         "dollars 500", ID_CMD_BASE + 26 },
    /* 换鱼缸 */
    { L"水母缸",            "shelf jelly 0", ID_CMD_BASE + 27 },
    { L"小鱼群",            "shelf minnows", ID_CMD_BASE + 28 },
    { L"食人鱼",            "shelf piranha", ID_CMD_BASE + 29 },
    { L"新建鱼缸",          "shelf new",  ID_CMD_BASE + 30 },
    /* 加物件补齐：固件 buy 支持的 13 件 + 繁育工具（之前漏了 5 件） */
    { L"买 南瓜",           "buy pumpkin", ID_CMD_BASE + 31 },
    { L"买 火山",           "buy volcano", ID_CMD_BASE + 32 },
    { L"买 螃蟹",           "buy crab",    ID_CMD_BASE + 33 },
    { L"买 章鱼",           "buy octopus", ID_CMD_BASE + 34 },
    { L"买 圣诞树",         "buy tree",    ID_CMD_BASE + 35 },
    { L"买 繁育工具",       "nest buy",    ID_CMD_BASE + 36 },
};

/* 加物件区的按钮顺序（g_cmds 下标）：13 件 + 繁育工具 + 沙币，3 列排 */
static const int kItemBtns[] = { 18, 19, 20, 21, 22, 23, 24, 25, 31, 32, 33, 34, 35, 36, 26 };

/* ---------- 日志 ---------- */
static void log_append_w(const wchar_t *text) {
    int len = GetWindowTextLengthW(g_log);
    if (len > 200000) { /* 太长就截掉前一半, 防止变卡 */
        SendMessageW(g_log, EM_SETSEL, 0, 100000);
        SendMessageW(g_log, EM_REPLACESEL, FALSE, (LPARAM)L"");
        len = GetWindowTextLengthW(g_log);
    }
    SendMessageW(g_log, EM_SETSEL, len, len);
    SendMessageW(g_log, EM_REPLACESEL, FALSE, (LPARAM)text);
    SendMessageW(g_log, EM_SCROLLCARET, 0, 0);
}

static void log_append_a(const char *text) {
    int n = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    if (n <= 0) { /* 不是 UTF-8 就按系统编码再试 */
        n = MultiByteToWideChar(CP_ACP, 0, text, -1, NULL, 0);
        if (n <= 0) return;
        wchar_t *w = (wchar_t *)malloc(n * sizeof(wchar_t));
        MultiByteToWideChar(CP_ACP, 0, text, -1, w, n);
        log_append_w(w);
        free(w);
        return;
    }
    wchar_t *w = (wchar_t *)malloc(n * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, text, -1, w, n);
    log_append_w(w);
    free(w);
}

/* ---------- 金币 ---------- */
/* 日志里两种余额写法都认: "sand dollars 5 (earned ...)" 和 "... balance 5" */
static void parse_coins(const char *text) {
    const char *p = strstr(text, "sand dollars ");
    int v = -1;
    if (p) v = atoi(p + 13);
    else {
        p = strstr(text, "balance ");
        if (p) v = atoi(p + 8);
    }
    if (v >= 0) {
        wchar_t w[32];
        swprintf(w, 32, L"金币: %d", v);
        SetWindowTextW(g_coins, w);
    }
}

/* ---------- 串口 ---------- */
static DWORD WINAPI reader_thread(LPVOID p) {
    (void)p;
    char buf[4096];
    DWORD n;
    while (!g_stop) {
        if (ReadFile(g_comm, buf, sizeof(buf) - 1, &n, NULL) && n > 0) {
            buf[n] = 0;
            char *copy = _strdup(buf);
            PostMessageW(g_hwnd, WM_APP_LOG, 0, (LPARAM)copy);
        } else {
            Sleep(10);
        }
    }
    return 0;
}

static BOOL send_line(const char *line) {
    if (g_comm == INVALID_HANDLE_VALUE) {
        log_append_w(L"[未连接串口, 先点 连接]\r\n");
        return FALSE;
    }
    char out[2048];
    int n = snprintf(out, sizeof(out), "%s\r\n", line);
    DWORD w = 0;
    if (!WriteFile(g_comm, out, (DWORD)n, &w, NULL) || w != (DWORD)n) {
        log_append_w(L"[发送失败]\r\n");
        return FALSE;
    }
    char echo[2100];
    snprintf(echo, sizeof(echo), ">> %s\r\n", line);
    log_append_a(echo);
    return TRUE;
}

static void send_cmd_text(void) {
    wchar_t w[1024];
    GetWindowTextW(g_cmd, w, 1024);
    if (!w[0]) return;
    char line[2048];
    WideCharToMultiByte(CP_UTF8, 0, w, -1, line, sizeof(line), NULL, NULL);
    send_line(line);
    SetWindowTextW(g_cmd, L"");
}

static void send_wifi(void) {
    wchar_t ssid[256], pass[256];
    GetWindowTextW(g_ssid, ssid, 256);
    GetWindowTextW(g_pass, pass, 256);
    if (!ssid[0]) { log_append_w(L"[SSID 为空]\r\n"); return; }
    char s[256], p[256], line[600];
    WideCharToMultiByte(CP_UTF8, 0, ssid, -1, s, sizeof(s), NULL, NULL);
    WideCharToMultiByte(CP_UTF8, 0, pass, -1, p, sizeof(p), NULL, NULL);
    if (p[0]) snprintf(line, sizeof(line), "wifi set ssid=%s pass=%s", s, p);
    else snprintf(line, sizeof(line), "wifi set ssid=%s", s);
    send_line(line);
}

static void send_token(void) {
    wchar_t tok[256];
    GetWindowTextW(g_token, tok, 256);
    if (!tok[0]) { log_append_w(L"[Token 为空, 要清掉请在命令栏输 danmaku token clear]\r\n"); return; }
    char t[256], line[300];
    WideCharToMultiByte(CP_UTF8, 0, tok, -1, t, sizeof(t), NULL, NULL);
    snprintf(line, sizeof(line), "danmaku token %s", t);
    send_line(line);
    SetWindowTextW(g_token, L"");
}

static HWND g_gift;
static HWND g_fishidx;
static HWND g_shelfidx;

static void send_shelf_swap(void) {
    wchar_t w[16];
    GetWindowTextW(g_shelfidx, w, 16);
    int n = _wtoi(w);
    char line[64];
    snprintf(line, sizeof(line), "shelf swap %d", n);
    send_line(line);
}

static void send_fish_sell(void) {
    wchar_t w[16];
    GetWindowTextW(g_fishidx, w, 16);
    int n = _wtoi(w);
    char line[64];
    snprintf(line, sizeof(line), "fish sell %d", n);   /* 顺序是 fish sell <n>, 不是 fish <n> sell */
    send_line(line);
}

/* 删除 / 收起物品: 下拉选物品, 三个按钮发 sell / shelve / unshelve */
static HWND g_item;
static const char *const g_item_codes[] = {
    "plant", "snail", "castle", "coral", "cluster", "shrimp", "urchin",
    "seahorse", "pumpkin", "volcano", "crab", "octopus", "tree",
};
static const wchar_t *const g_item_labels[] = {
    L"植物", L"蜗牛", L"城堡", L"珊瑚", L"簇珊瑚", L"虾", L"海胆",
    L"海马", L"南瓜", L"火山", L"螃蟹", L"章鱼", L"圣诞树",
};
#define ITEM_N (sizeof(g_item_codes) / sizeof(g_item_codes[0]))

static void send_item_cmd(const char *verb) {
    int sel = (int)SendMessageW(g_item, CB_GETCURSEL, 0, 0);
    if (sel < 0 || sel >= (int)ITEM_N) { log_append_w(L"[先选一个物品]\r\n"); return; }
    char line[64];
    snprintf(line, sizeof(line), "%s %s", verb, g_item_codes[sel]);
    send_line(line);
}

static void send_gift(void) {
    wchar_t nm[64];
    GetWindowTextW(g_gift, nm, 64);
    char n[64], line[128];
    WideCharToMultiByte(CP_UTF8, 0, nm, -1, n, sizeof(n), NULL, NULL);
    if (n[0]) snprintf(line, sizeof(line), "gift %s", n);
    else snprintf(line, sizeof(line), "gift");
    send_line(line);
}

static int cmp_port(const void *a, const void *b) {
    int na = atoi((const char *)a + 3), nb = atoi((const char *)b + 3);
    return na - nb;
}

static void fill_ports(void) {
    HKEY h;
    char names[64][16];
    int count = 0;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DEVICEMAP\\SERIALCOMM",
                      0, KEY_READ, &h) == ERROR_SUCCESS) {
        char vname[64], data[32];
        DWORD vi, di, type;
        for (DWORD i = 0; i < 64; i++) {
            vi = sizeof(vname); di = sizeof(data);
            if (RegEnumValueA(h, i, vname, &vi, NULL, &type,
                              (BYTE *)data, &di) != ERROR_SUCCESS) break;
            if (count < 64) { strncpy(names[count], data, 15); names[count][15] = 0; count++; }
        }
        RegCloseKey(h);
    }
    if (count == 0) { /* 注册表里没有就列 COM1..COM16 让用户自己选 */
        for (int i = 1; i <= 16; i++) { snprintf(names[count], 16, "COM%d", i); count++; }
    }
    qsort(names, count, 16, cmp_port);
    SendMessageW(g_port, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < count; i++) {
        wchar_t w[16];
        MultiByteToWideChar(CP_ACP, 0, names[i], -1, w, 16);
        SendMessageW(g_port, CB_ADDSTRING, 0, (LPARAM)w);
    }
    /* 默认选中 COM3 (喵伴常用), 没有就选第一个 */
    int sel = 0;
    for (int i = 0; i < count; i++) if (!strcmp(names[i], "COM3")) sel = i;
    SendMessageW(g_port, CB_SETCURSEL, sel, 0);
}

static void do_connect(void) {
    wchar_t wp[32], wb[32];
    GetWindowTextW(g_port, wp, 32);
    GetWindowTextW(g_baud, wb, 32);
    char port[32];
    WideCharToMultiByte(CP_ACP, 0, wp, -1, port, sizeof(port), NULL, NULL);
    int baud;
    { char b[32]; WideCharToMultiByte(CP_ACP, 0, wb, -1, b, sizeof(b), NULL, NULL); baud = atoi(b); }
    if (baud <= 0) baud = 115200;

    char dev[48];
    snprintf(dev, sizeof(dev), "\\\\.\\%s", port);
    HANDLE h = CreateFileA(dev, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        wchar_t m[128];
        swprintf(m, 128, L"[打不开 %hs, 可能被 idf.py monitor 或别的串口工具占着]\r\n", port);
        log_append_w(m);
        return;
    }
    DCB dcb; memset(&dcb, 0, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    GetCommState(h, &dcb);
    dcb.BaudRate = (DWORD)baud;
    dcb.ByteSize = 8; dcb.Parity = NOPARITY; dcb.StopBits = ONESTOPBIT;
    dcb.fDtrControl = DTR_CONTROL_DISABLE;   /* 不置 DTR/RTS: 不复位芯片 */
    dcb.fRtsControl = RTS_CONTROL_DISABLE;
    dcb.fBinary = TRUE;
    SetCommState(h, &dcb);
    COMMTIMEOUTS to = { MAXDWORD, 0, 0, 0, 0 };
    SetCommTimeouts(h, &to);
    SetupComm(h, 8192, 8192);

    g_comm = h;
    g_stop = FALSE;
    g_thread = CreateThread(NULL, 0, reader_thread, NULL, 0, NULL);
    SetWindowTextW(GetDlgItem(g_hwnd, ID_BTN_CONN), L"断开");
    EnableWindow(g_port, FALSE);
    EnableWindow(g_baud, FALSE);
    wchar_t st[128];
    swprintf(st, 128, L"已连接 %hs, %d 8N1", port, baud);
    SetWindowTextW(g_status, st);
    wchar_t m[128];
    swprintf(m, 128, L"[已连接 %hs]\r\n", port);
    log_append_w(m);
    send_line("dollars");   /* 连上就问一次余额, 顶栏显示金币 */
}

static void do_disconnect(void) {
    g_stop = TRUE;
    if (g_thread) { WaitForSingleObject(g_thread, 1000); CloseHandle(g_thread); g_thread = NULL; }
    if (g_comm != INVALID_HANDLE_VALUE) { CloseHandle(g_comm); g_comm = INVALID_HANDLE_VALUE; }
    SetWindowTextW(GetDlgItem(g_hwnd, ID_BTN_CONN), L"连接");
    EnableWindow(g_port, TRUE);
    EnableWindow(g_baud, TRUE);
    SetWindowTextW(g_status, L"未连接");
    log_append_w(L"[已断开]\r\n");
}

static void save_log(void) {
    OPENFILENAMEW ofn; wchar_t path[MAX_PATH] = L"serial-log.txt";
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFile = path;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = L"文本文件 (*.txt)\0*.txt\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrDefExt = L"txt";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameW(&ofn)) return;
    int len = GetWindowTextLengthW(g_log);
    wchar_t *w = (wchar_t *)malloc((len + 1) * sizeof(wchar_t));
    GetWindowTextW(g_log, w, len + 1);
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *a = (char *)malloc(n);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, a, n, NULL, NULL);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD wr; WriteFile(f, a, (DWORD)(n - 1), &wr, NULL);
        CloseHandle(f);
        log_append_w(L"[日志已保存]\r\n");
    } else log_append_w(L"[保存失败]\r\n");
    free(w); free(a);
}

/* ---------- 界面 ---------- */
static HWND ctl(const wchar_t *cls, const wchar_t *txt, DWORD st, int x, int y, int w, int h, int id) {
    HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | st,
                             x, y, w, h, g_hwnd, (HMENU)(INT_PTR)id,
                             GetModuleHandle(NULL), NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    return c;
}

static void build_ui(void) {
    ctl(L"STATIC", L"串口:", SS_LEFT, 12, 14, 40, 20, -1);
    g_port = ctl(L"COMBOBOX", L"", CBS_DROPDOWN | WS_VSCROLL, 52, 10, 110, 200, ID_COMBO_PORT);
    ctl(L"STATIC", L"波特率:", SS_LEFT, 172, 14, 48, 20, -1);
    g_baud = ctl(L"COMBOBOX", L"", CBS_DROPDOWN | WS_VSCROLL, 220, 10, 90, 200, ID_COMBO_BAUD);
    const wchar_t *bauds[] = { L"115200", L"9600", L"57600", L"230400", NULL };
    for (int i = 0; bauds[i]; i++) SendMessageW(g_baud, CB_ADDSTRING, 0, (LPARAM)bauds[i]);
    SendMessageW(g_baud, CB_SETCURSEL, 0, 0);
    ctl(L"BUTTON", L"连接", BS_PUSHBUTTON, 322, 9, 70, 26, ID_BTN_CONN);
    g_status = ctl(L"STATIC", L"未连接", SS_LEFT, 404, 14, 230, 20, ID_TXT_STATUS);
    g_coins = ctl(L"STATIC", L"金币: —", SS_LEFT, 644, 14, 100, 20, ID_TXT_COINS);
    ctl(L"BUTTON", L"刷新金币", BS_PUSHBUTTON, 752, 9, 80, 26, ID_BTN_COINS);

    g_log = ctl(L"EDIT", L"", WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                12, 42, 880, 300, ID_EDIT_LOG);
    /* EDIT 默认只存 32KB, 满了 EM_REPLACESEL 就静默丢掉新内容, 表现为日志一多就不再显示最新。
       上限放宽到 1M, 再由 log_append_w 里超过 200K 时截掉前一半来兜底。 */
    SendMessageW(g_log, EM_SETLIMITTEXT, 1000000, 0);
    SendMessageW(g_log, WM_SETFONT, (WPARAM)CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
        FIXED_PITCH | FF_MODERN, L"Consolas"), TRUE);

    ctl(L"STATIC", L"命令:", SS_LEFT, 12, 354, 40, 20, -1);
    g_cmd = ctl(L"EDIT", L"", ES_AUTOHSCROLL, 52, 350, 690, 26, ID_EDIT_CMD);
    ctl(L"BUTTON", L"发送", BS_DEFPUSHBUTTON, 752, 349, 64, 28, ID_BTN_SEND);
    ctl(L"BUTTON", L"清空", BS_PUSHBUTTON, 824, 349, 68, 28, ID_BTN_CLEAR);

    /* 鱼缸组 */
    ctl(L"BUTTON", L"鱼缸", BS_GROUPBOX, 12, 388, 280, 196, -1);
    int fx[2] = { 22, 156 }, fy = 408;
    for (int i = 0; i < 7; i++) {
        int col = i % 2, row = i / 2;
        ctl(L"BUTTON", g_cmds[i].label, BS_PUSHBUTTON,
            fx[col], fy + row * 32, 126, 26, g_cmds[i].id);
    }
    ctl(L"BUTTON", L"保存日志", BS_PUSHBUTTON, 22, fy + 4 * 32, 126, 26, ID_BTN_SAVE);

    /* 显示组 */
    ctl(L"BUTTON", L"显示", BS_GROUPBOX, 300, 388, 140, 196, -1);
    for (int i = 7; i < 12; i++)
        ctl(L"BUTTON", g_cmds[i].label, BS_PUSHBUTTON, 310, 408 + (i - 7) * 32, 120, 26, g_cmds[i].id);

    /* WiFi / 弹幕组 */
    ctl(L"BUTTON", L"WiFi / 弹幕", BS_GROUPBOX, 448, 388, 444, 196, -1);
    ctl(L"STATIC", L"SSID:", SS_LEFT, 460, 414, 44, 20, -1);
    g_ssid = ctl(L"EDIT", L"", ES_AUTOHSCROLL, 504, 410, 180, 26, ID_EDIT_SSID);
    ctl(L"STATIC", L"密码:", SS_LEFT, 692, 414, 40, 20, -1);
    g_pass = ctl(L"EDIT", L"", ES_AUTOHSCROLL | ES_PASSWORD, 732, 410, 148, 26, ID_EDIT_PASS);
    ctl(L"BUTTON", L"保存并连接 WiFi", BS_PUSHBUTTON, 460, 446, 150, 28, ID_BTN_WIFI_SET);
    ctl(L"BUTTON", g_cmds[13].label, BS_PUSHBUTTON, 620, 446, 120, 28, g_cmds[13].id);
    ctl(L"STATIC", L"弹幕 Token:", SS_LEFT, 460, 488, 74, 20, -1);
    g_token = ctl(L"EDIT", L"", ES_AUTOHSCROLL | ES_PASSWORD, 540, 484, 230, 26, ID_EDIT_TOKEN);
    ctl(L"BUTTON", L"设置 Token", BS_PUSHBUTTON, 780, 483, 100, 28, ID_BTN_TOKEN);
    ctl(L"BUTTON", g_cmds[12].label, BS_PUSHBUTTON, 460, 520, 120, 28, g_cmds[12].id);
    ctl(L"STATIC", L"Token 不回显, 只存板子 NVS 里; 留空 = 局域网免验证, 别暴露到公网。",
        SS_LEFT, 460, 556, 420, 20, -1);

    /* 加鱼组 */
    ctl(L"BUTTON", L"加鱼", BS_GROUPBOX, 12, 592, 440, 196, -1);
    ctl(L"STATIC", L"名字:", SS_LEFT, 24, 618, 40, 20, -1);
    g_gift = ctl(L"EDIT", L"", ES_AUTOHSCROLL, 64, 614, 130, 26, ID_EDIT_GIFT);
    ctl(L"BUTTON", L"送一条鱼 gift", BS_PUSHBUTTON, 204, 613, 130, 28, ID_BTN_GIFT);
    ctl(L"BUTTON", L"繁育配对 0+1", BS_PUSHBUTTON, 344, 613, 96, 28, ID_BTN_NEST);
    int gy = 650;
    for (int i = 14; i <= 17; i++)
        ctl(L"BUTTON", g_cmds[i].label, BS_PUSHBUTTON, 24 + (i - 14) * 108, gy, 100, 28, g_cmds[i].id);
    ctl(L"BUTTON", L"列出鱼", BS_PUSHBUTTON, 24, 688, 90, 28, ID_BTN_FISHLIST);
    ctl(L"STATIC", L"编号:", SS_LEFT, 124, 694, 40, 20, -1);
    g_fishidx = ctl(L"EDIT", L"0", ES_AUTOHSCROLL, 164, 688, 40, 26, ID_EDIT_FISHIDX);
    ctl(L"BUTTON", L"卖掉这条鱼", BS_PUSHBUTTON, 214, 688, 110, 28, ID_BTN_FISHSELL);
    ctl(L"STATIC", L"买小鱼是商店里待售的三条; 繁育默认 0 和 1 号配对, 换鱼输 nest pair <a> <b>。",
        SS_LEFT, 24, 726, 416, 20, -1);
    ctl(L"STATIC", L"卖鱼按身价返沙币; 缸里至少留两条, 有欠着欢迎仪式的小鱼时卖不了。",
        SS_LEFT, 24, 748, 416, 20, -1);

    /* 加物件组 */
    ctl(L"BUTTON", L"加物件", BS_GROUPBOX, 460, 592, 432, 196, -1);
    for (int k = 0; k < (int)(sizeof(kItemBtns) / sizeof(kItemBtns[0])); k++) {
        int i = kItemBtns[k];
        ctl(L"BUTTON", g_cmds[i].label, BS_PUSHBUTTON,
            472 + (k % 3) * 142, 612 + (k / 3) * 32, 134, 26, g_cmds[i].id);
    }

    /* 删除 / 收起物品组 */
    ctl(L"BUTTON", L"删除 / 收起物品", BS_GROUPBOX, 12, 796, 880, 96, -1);
    ctl(L"STATIC", L"物品:", SS_LEFT, 24, 824, 40, 20, -1);
    g_item = ctl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 64, 820, 130, 200, ID_COMBO_ITEM);
    for (int i = 0; i < (int)ITEM_N; i++)
        SendMessageW(g_item, CB_ADDSTRING, 0, (LPARAM)g_item_labels[i]);
    SendMessageW(g_item, CB_SETCURSEL, 0, 0);
    ctl(L"BUTTON", L"卖掉 (拿回20%)", BS_PUSHBUTTON, 204, 819, 130, 28, ID_BTN_ITEMSELL);
    ctl(L"BUTTON", L"收起", BS_PUSHBUTTON, 344, 819, 80, 28, ID_BTN_ITEMSHELVE);
    ctl(L"BUTTON", L"拿回", BS_PUSHBUTTON, 434, 819, 80, 28, ID_BTN_ITEMUNSHELVE);
    ctl(L"STATIC", L"卖掉是彻底删除, 只返 20% 的钱; 收起是收到架子上, 还能拿回来。蜗牛卖不掉, 只能收起。",
        SS_LEFT, 524, 824, 356, 20, -1);

    /* 换鱼缸组 */
    ctl(L"BUTTON", L"换鱼缸", BS_GROUPBOX, 12, 900, 880, 96, -1);
    ctl(L"BUTTON", L"列出鱼缸", BS_PUSHBUTTON, 24, 928, 100, 28, ID_BTN_SHELFLIST);
    ctl(L"STATIC", L"编号:", SS_LEFT, 134, 934, 40, 20, -1);
    g_shelfidx = ctl(L"EDIT", L"0", ES_AUTOHSCROLL, 174, 928, 40, 26, ID_EDIT_SHELFIDX);
    ctl(L"BUTTON", L"切换过去", BS_PUSHBUTTON, 224, 928, 90, 28, ID_BTN_SHELFSWAP);
    int sx = 330;
    for (int i = 27; i <= 30; i++) {
        ctl(L"BUTTON", g_cmds[i].label, BS_PUSHBUTTON, sx, 928, 90, 28, g_cmds[i].id);
        sx += 100;
    }
    ctl(L"STATIC", L"先点列出鱼缸看编号, 再切换; 切换会保存当前缸并重启到新缸。实验缸水母/小鱼群/食人鱼已解锁。",
        SS_LEFT, 24, 964, 856, 20, -1);
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_APP_LOG: {
        char *copy = (char *)lp;
        parse_coins(copy);
        log_append_a(copy);
        free(copy);
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == ID_BTN_CONN) {
            if (g_comm == INVALID_HANDLE_VALUE) do_connect(); else do_disconnect();
        } else if (id == ID_BTN_SEND) send_cmd_text();
        else if (id == ID_BTN_CLEAR) SetWindowTextW(g_log, L"");
        else if (id == ID_BTN_SAVE) save_log();
        else if (id == ID_BTN_WIFI_SET) send_wifi();
        else if (id == ID_BTN_TOKEN) send_token();
        else if (id == ID_BTN_GIFT) send_gift();
        else if (id == ID_BTN_NEST) send_line("nest pair 0 1");
        else if (id == ID_BTN_COINS) send_line("dollars");
        else if (id == ID_BTN_FISHLIST) send_line("fish");
        else if (id == ID_BTN_FISHSELL) send_fish_sell();
        else if (id == ID_BTN_ITEMSELL) send_item_cmd("sell");
        else if (id == ID_BTN_ITEMSHELVE) send_item_cmd("shelve");
        else if (id == ID_BTN_ITEMUNSHELVE) send_item_cmd("unshelve");
        else if (id == ID_BTN_SHELFLIST) send_line("shelf list");
        else if (id == ID_BTN_SHELFSWAP) send_shelf_swap();
        else if (id >= ID_CMD_BASE && id < ID_CMD_BASE + 40) {
            for (int i = 0; i < (int)(sizeof(g_cmds) / sizeof(g_cmds[0])); i++)
                if (g_cmds[i].id == id) { send_line(g_cmds[i].cmd); break; }
        }
        return 0;
    }
    case WM_KEYDOWN:
        return 0;
    case WM_CLOSE:
        if (g_comm != INVALID_HANDLE_VALUE) do_disconnect();
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE h, HINSTANCE p, LPSTR c, int show) {
    (void)p; (void)c;
    g_font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = wndproc;
    wc.hInstance = h;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"TankSerialClass";
    RegisterClassW(&wc);

    g_hwnd = CreateWindowExW(0, L"TankSerialClass", L"鱼缸串口控制台 - Pocket Tank / EchoEar",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 920, 1036, NULL, NULL, h, NULL);
    build_ui();
    fill_ports();
    ShowWindow(g_hwnd, show);
    UpdateWindow(g_hwnd);
    log_append_w(L"鱼缸串口控制台\r\n选串口 (一般是 COM3), 点 连接, 然后点按钮或在命令栏输命令。\r\n注意: 连着串口时请先关掉 idf.py monitor, 一个串口只能一个人用。\r\n");

    /* 回车发送: 消息循环里截获命令栏的回车 */
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0)) {
        if (m.message == WM_KEYDOWN && m.wParam == VK_RETURN && m.hwnd == g_cmd) {
            send_cmd_text();
            continue;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}
