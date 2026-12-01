/* ============================================================================
 * File: e84_gui_monitor32_config.c
 * Target: 32-bit MinGW (i686-w64-mingw32-gcc) Win32 GUI executable (.exe)
 * Purpose: Auto-detect available USB and Bluetooth SPP virtual COM ports,
 *          provide a GUI settings dialog for custom E84 signal bit/pin
 *          mappings and 8-bit / 16-bit mode selection, decode E84 streams,
 *          analyze shared/interlock logic, and display UTF-8 text safely via
 *          Win32 Unicode controls even on non-Unicode OS locales.
 * 目的：以 32-bit MinGW C 編譯為 Win32 GUI 執行檔，自動列舉可用 COM Port、
 *       提供圖形化「腳位 / 16-bit 設定」介面自訂各 E84 訊號位元對應與
 *       8-bit / 16-bit 模式、解析共用邏輯，並全程以 UTF-8 轉 UTF-16 輸出
 *       至 Win32 Unicode 控制項，避免非 Unicode 系統語系亂碼。
 
 * gcc -Wall -finput-charset=UTF-8 %PROJECT%.c resource.o -o %PROJECT%.exe -mwindows -static -lcomctl32 -lcomdlg32 -lgdi32 -luser32
 * ============================================================================ */

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef _WIN32_IE
#define _WIN32_IE 0x0500
#endif

#include <windows.h>
#include <commctrl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* Main window control IDs */
/* 主視窗控制項 ID */
#define IDC_COMBO_PORT    101
#define IDC_BTN_REFRESH   102
#define IDC_COMBO_BAUD    103
#define IDC_COMBO_MODE    104
#define IDC_BTN_CONFIG    105
#define IDC_BTN_CONNECT   106
#define IDC_BTN_CLEAR     107
#define IDC_EDIT_OUTPUT   108

/* Config dialog control IDs */
/* 設定對話框控制項 ID */
#define IDC_CFG_MODE_8BIT   201
#define IDC_CFG_MODE_16BIT  202
#define IDC_CFG_BTN_RESET   203
#define IDC_CFG_BTN_APPLY   204
#define IDC_CFG_BTN_CANCEL  205
#define IDC_CFG_BIT_BASE    300  /* 300 .. 300 + E84_SIG_COUNT - 1 */

/* Custom message from worker thread to GUI thread */
/* 背景執行緒傳送至 GUI 主執行緒的自訂訊息 */
#define WM_APP_E84_LOG      (WM_APP + 1)

#define MAX_FOUND_PORTS     128

/* Configurable E84 signal entries */
/* 可自訂位元腳位的 E84 訊號項目清單 */
typedef enum {
    E84_SIG_VALID = 0,
    E84_SIG_CS0,
    E84_SIG_CS1,
    E84_SIG_TR_REQ,
    E84_SIG_BUSY,
    E84_SIG_COMPT,
    E84_SIG_L_REQ,
    E84_SIG_U_REQ,
    E84_SIG_HO_AVBL,
    E84_SIG_ES,
    E84_SIG_COUNT
} E84SignalIndex;

typedef struct {
    const char *name;
    const char *desc_zh;
    int default_bit_8;   /* 0..7 or -1 if unused in 8-bit mode */
    int default_bit_16;  /* 0..15 or -1 if unused */
} E84SignalMeta;

static const E84SignalMeta g_sig_meta[E84_SIG_COUNT] = {
    { "VALID",   "交握有效 (AGV->EQ)",      0,  0 },
    { "CS_0",    "共用選擇 0 (AGV->EQ)",    1,  1 },
    { "CS_1",    "共用選擇 1 (AGV->EQ)",    2,  2 },
    { "TR_REQ",  "移載請求 (AGV->EQ)",      3,  3 },
    { "BUSY",    "移載進行中 (AGV->EQ)",    4,  4 },
    { "COMPT",   "移載完成 (AGV->EQ)",      5,  5 },
    { "L_REQ",   "裝載請求 (EQ->AGV)",      6,  6 },
    { "U_REQ",   "卸載請求 (EQ->AGV)",      7,  7 },
    { "HO_AVBL", "交握可用 (EQ->AGV)",     -1,  8 },
    { "ES",      "外部停止/緊急 (EQ->AGV)", -1,  9 }
};

typedef struct {
    BOOL use_16bit;                 /* FALSE = 8-bit (1 byte), TRUE = 16-bit (2 bytes LE) */
    int bit_map_8[E84_SIG_COUNT];   /* Bit index 0..7, or -1 for disabled */
    int bit_map_16[E84_SIG_COUNT];  /* Bit index 0..15, or -1 for disabled */
} E84PinConfig;

typedef struct {
    HWND hMain;
    HWND hComboPort;
    HWND hBtnRefresh;
    HWND hComboBaud;
    HWND hComboMode;
    HWND hBtnConfig;
    HWND hBtnConnect;
    HWND hBtnClear;
    HWND hEditOut;
    HFONT hFont;

    volatile LONG running;
    volatile LONG connected;
    HANDLE hSerial;
    HANDLE hThread;

    E84PinConfig cfg;

    uint16_t prev_word;
    BOOL has_prev_word;
    char line_buf[512];
    size_t line_pos;
} AppState32;

typedef struct {
    E84PinConfig working_cfg;
    HWND hRadio8;
    HWND hRadio16;
    HWND hComboBits[E84_SIG_COUNT];
    HWND hEditHint;
    HFONT hFont;
    BOOL applied;
} ConfigDialogState;

static AppState32 g_app;

/* Initialize default 8-bit and 16-bit bit mappings */
/* 初始化預設 8-bit 與 16-bit 腳位對應表 */
static void reset_default_pin_config(E84PinConfig *cfg) {
    if (!cfg) {
        return;
    }
    cfg->use_16bit = FALSE;
    for (int i = 0; i < E84_SIG_COUNT; i++) {
        cfg->bit_map_8[i]  = g_sig_meta[i].default_bit_8;
        cfg->bit_map_16[i] = g_sig_meta[i].default_bit_16;
    }
}

/* Convert UTF-8 string to heap-allocated UTF-16 wide string */
/* 將 UTF-8 字串轉換為 UTF-16 寬字元字串，供 Unicode Win32 控制項使用 */
static wchar_t* utf8_to_wide(const char *utf8_str) {
    if (!utf8_str) {
        return NULL;
    }
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8_str, -1, NULL, 0);
    if (wlen <= 0) {
        return NULL;
    }
    wchar_t *wbuf = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
    if (!wbuf) {
        return NULL;
    }
    if (MultiByteToWideChar(CP_UTF8, 0, utf8_str, -1, wbuf, wlen) <= 0) {
        free(wbuf);
        return NULL;
    }
    return wbuf;
}

/* Convert UTF-16 wide string to UTF-8 buffer */
/* 將 UTF-16 寬字元字串轉換為 UTF-8 位元組字串 */
static void wide_to_utf8(const wchar_t *wstr, char *out_utf8, size_t out_sz) {
    if (!out_utf8 || out_sz == 0) {
        return;
    }
    out_utf8[0] = '\0';
    if (!wstr) {
        return;
    }
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out_utf8, (int)out_sz, NULL, NULL);
}

/* Read configured bit value (0 or 1) for a given signal from 16-bit word */
/* 依目前設定的腳位對應表，自狀態字元取出指定 E84 訊號電位（0 或 1） */
static int get_signal_level(const E84PinConfig *cfg, uint16_t word, E84SignalIndex sig) {
    int bit_pos = cfg->use_16bit ? cfg->bit_map_16[sig] : cfg->bit_map_8[sig];
    int max_bit = cfg->use_16bit ? 15 : 7;
    if (bit_pos < 0 || bit_pos > max_bit) {
        return 0;
    }
    return ((word >> bit_pos) & 1u) ? 1 : 0;
}

/* Append UTF-8 text to main GUI multiline EDIT control */
/* 在 GUI 主執行緒中將 UTF-8 訊息附加至多行文字框並自動捲動至底 */
static void append_gui_log_utf8(const char *utf8_msg) {
    if (!g_app.hEditOut || !utf8_msg) {
        return;
    }
    wchar_t *wmsg = utf8_to_wide(utf8_msg);
    if (!wmsg) {
        return;
    }

    int text_len = GetWindowTextLengthW(g_app.hEditOut);
    if (text_len > 450000) {
        SendMessageW(g_app.hEditOut, EM_SETSEL, 0, (LPARAM)(text_len / 2));
        SendMessageW(g_app.hEditOut, EM_REPLACESEL, FALSE, (LPARAM)L"");
        text_len = GetWindowTextLengthW(g_app.hEditOut);
    }

    SendMessageW(g_app.hEditOut, EM_SETSEL, (WPARAM)text_len, (LPARAM)text_len);
    SendMessageW(g_app.hEditOut, EM_REPLACESEL, FALSE, (LPARAM)wmsg);
    SendMessageW(g_app.hEditOut, EM_SCROLLCARET, 0, 0);

    free(wmsg);
}

/* Post UTF-8 message from background reader thread to GUI thread */
/* 由背景序列埠執行緒透過 PostMessage 將 UTF-8 訊息交由 GUI 執行緒顯示 */
static void post_log_from_worker(const char *utf8_msg) {
    if (!g_app.hMain || !utf8_msg) {
        return;
    }
    size_t len = strlen(utf8_msg);
    char *copy = (char *)malloc(len + 1);
    if (!copy) {
        return;
    }
    memcpy(copy, utf8_msg, len + 1);
    if (!PostMessageW(g_app.hMain, WM_APP_E84_LOG, 0, (LPARAM)copy)) {
        free(copy);
    }
}

/* Format COM port name (adds \\.\ prefix for COM10 and above) */
/* 格式化 COM Port 名稱，COM10 以上自動加上 \\.\ 前綴 */
static void format_port_name(const char *input, char *out, size_t out_sz) {
    int port_num = 0;
    if (_strnicmp(input, "\\\\.\\", 4) == 0) {
        snprintf(out, out_sz, "%s", input);
        return;
    }
    if (_strnicmp(input, "COM", 3) == 0 && sscanf(input + 3, "%d", &port_num) == 1 && port_num >= 10) {
        snprintf(out, out_sz, "\\\\.\\%s", input);
    } else {
        snprintf(out, out_sz, "%s", input);
    }
}

/* Check COM port presence via QueryDosDeviceW */
/* 透過 QueryDosDeviceW 查詢系統中是否存在指定 COM 埠號 */
static BOOL is_com_port_present(int port_num) {
    wchar_t dev_name[32];
    wchar_t target_buf[256];
    _snwprintf(dev_name, 31, L"COM%d", port_num);
    dev_name[31] = L'\0';
    return (QueryDosDeviceW(dev_name, target_buf, 256) > 0) ? TRUE : FALSE;
}

static int cmp_int_asc(const void *a, const void *b) {
    int ia = *(const int *)a;
    int ib = *(const int *)b;
    return (ia > ib) - (ia < ib);
}

/* Auto-detect available COM ports and populate drop-down list */
/* 自動掃描可用的 USB 與藍牙虛擬 COM Port 並填入下拉選單 */
static void refresh_com_ports(BOOL log_result) {
    if (!g_app.hComboPort) {
        return;
    }

    wchar_t prev_sel[64] = {0};
    GetWindowTextW(g_app.hComboPort, prev_sel, 64);

    int found_nums[MAX_FOUND_PORTS];
    int found_count = 0;

    for (int p = 1; p <= 255 && found_count < MAX_FOUND_PORTS; p++) {
        if (is_com_port_present(p)) {
            found_nums[found_count++] = p;
        }
    }

    qsort(found_nums, (size_t)found_count, sizeof(int), cmp_int_asc);
    SendMessageW(g_app.hComboPort, CB_RESETCONTENT, 0, 0);

    int restore_idx = -1;
    char summary_utf8[512] = {0};
    size_t sum_pos = 0;

    for (int i = 0; i < found_count; i++) {
        wchar_t wlabel[32];
        _snwprintf(wlabel, 31, L"COM%d", found_nums[i]);
        wlabel[31] = L'\0';

        int idx = (int)SendMessageW(g_app.hComboPort, CB_ADDSTRING, 0, (LPARAM)wlabel);
        if (restore_idx < 0 && prev_sel[0] != L'\0' && _wcsicmp(prev_sel, wlabel) == 0) {
            restore_idx = idx;
        }

        if (sum_pos < sizeof(summary_utf8) - 16) {
            sum_pos += (size_t)snprintf(
                summary_utf8 + sum_pos,
                sizeof(summary_utf8) - sum_pos,
                "%sCOM%d",
                (i == 0) ? "" : ", ",
                found_nums[i]
            );
        }
    }

    if (found_count > 0) {
        SendMessageW(g_app.hComboPort, CB_SETCURSEL, (WPARAM)(restore_idx >= 0 ? restore_idx : 0), 0);
    } else {
        SetWindowTextW(g_app.hComboPort, L"");
    }

    if (log_result) {
        char msg[640];
        if (found_count > 0) {
            snprintf(msg, sizeof(msg),
                     "[INFO] COM Port found %d = %s\r\n",
                     found_count, summary_utf8);
        } else {
            snprintf(msg, sizeof(msg),
                     "[WARN] no COM Port found，check USB-COM or SPP\r\n");
        }
        append_gui_log_utf8(msg);
    }
}

/* Open USB-to-serial or Bluetooth SPP virtual COM port */
/* 開啟 USB 轉串口或藍牙 SPP 虛擬 COM Port */
static HANDLE open_serial_port(const char *port_name, DWORD baud_rate) {
    char win_port[128];
    format_port_name(port_name, win_port, sizeof(win_port));

    HANDLE hSerial = CreateFileA(
        win_port,
        GENERIC_READ | GENERIC_WRITE,
        0,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );

    if (hSerial == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }

    DCB dcb;
    ZeroMemory(&dcb, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(hSerial, &dcb)) {
        CloseHandle(hSerial);
        return INVALID_HANDLE_VALUE;
    }

    dcb.BaudRate    = baud_rate;
    dcb.ByteSize    = 8;
    dcb.Parity      = NOPARITY;
    dcb.StopBits    = ONESTOPBIT;
    dcb.fBinary     = TRUE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;

    if (!SetCommState(hSerial, &dcb)) {
        CloseHandle(hSerial);
        return INVALID_HANDLE_VALUE;
    }

    COMMTIMEOUTS timeouts;
    ZeroMemory(&timeouts, sizeof(timeouts));
    timeouts.ReadIntervalTimeout        = 30;
    timeouts.ReadTotalTimeoutConstant   = 100;
    timeouts.ReadTotalTimeoutMultiplier = 5;
    SetCommTimeouts(hSerial, &timeouts);
    PurgeComm(hSerial, PURGE_RXCLEAR | PURGE_TXCLEAR);

    return hSerial;
}

/* Infer current E84 handshake stage */
/* 推判目前 E84 交握階段 */
static const char* infer_e84_phase(int valid, int tr_req, int busy, int compt, int l_req, int u_req, int es) {
    if (es) {
        return "EMO or EXTERNAL_STOP (ES=1)";
    }
    if (!valid && !tr_req && !busy && !compt && !l_req && !u_req) {
        return "IDLE";
    }
    if (compt && busy) {
        return "TRANSFER_COMPLETE (COMPT + BUSY)";
    }
    if (compt) {
        return "COMPLETE_ASSERTED (COMPT)";
    }
    if (busy && (l_req || u_req)) {
        return u_req ? "UNLOAD_IN_PROGRESS (BUSY + U_REQ)"
                     : "LOAD_IN_PROGRESS (BUSY + L_REQ)";
    }
    if (valid && tr_req && (l_req || u_req)) {
        return "READY_FOR_TRANSFER (VALID + TR_REQ + REQ)";
    }
    if (valid || tr_req || l_req || u_req) {
        return "HANDSHAKE_NEGOTIATION";
    }
    return "ACTIVE_STATE";
}

/* Format and emit E84 word report according to current 8-bit/16-bit & pin config */
/* 依目前 8-bit/16-bit 模式與自訂腳位對應表，翻譯 E84 狀態並解析共用與互鎖邏輯 */
static void emit_e84_word_report(uint16_t val) {
    E84PinConfig cfg = g_app.cfg;
    BOOL is_16 = cfg.use_16bit;

    int s_val[E84_SIG_COUNT];
    int prev_val[E84_SIG_COUNT];
    BOOL has_prev = g_app.has_prev_word;
    uint16_t prev = g_app.prev_word;

    for (int i = 0; i < E84_SIG_COUNT; i++) {
        s_val[i] = get_signal_level(&cfg, val, (E84SignalIndex)i);
        prev_val[i] = has_prev ? get_signal_level(&cfg, prev, (E84SignalIndex)i) : 0;
    }

    SYSTEMTIME st;
    GetLocalTime(&st);

    char out[3072];
    size_t pos = 0;

    if (is_16) {
        pos += (size_t)snprintf(
            out + pos, sizeof(out) - pos,
            "[%02u:%02u:%02u.%03u] [16-bit] RAW=0x%04X (%u)\r\n",
            (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond, (unsigned)st.wMilliseconds,
            (unsigned)val, (unsigned)val
        );
    } else {
        pos += (size_t)snprintf(
            out + pos, sizeof(out) - pos,
            "[%02u:%02u:%02u.%03u] [8-bit] RAW=0x%02X (%u)\r\n",
            (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond, (unsigned)st.wMilliseconds,
            (unsigned)(val & 0xFFu), (unsigned)(val & 0xFFu)
        );
    }

    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "  [訊號翻譯] ");
    for (int i = 0; i < E84_SIG_COUNT; i++) {
        int bit_pos = is_16 ? cfg.bit_map_16[i] : cfg.bit_map_8[i];
        if (bit_pos >= 0 && pos < sizeof(out) - 48) {
            pos += (size_t)snprintf(
                out + pos, sizeof(out) - pos,
                "%s(b%d)=%d  ",
                g_sig_meta[i].name, bit_pos, s_val[i]
            );
        }
    }
    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "\r\n");

    pos += (size_t)snprintf(
        out + pos, sizeof(out) - pos,
        "  [共用/階段解析] 階段：%s\r\n",
        infer_e84_phase(
            s_val[E84_SIG_VALID],
            s_val[E84_SIG_TR_REQ],
            s_val[E84_SIG_BUSY],
            s_val[E84_SIG_COMPT],
            s_val[E84_SIG_L_REQ],
            s_val[E84_SIG_U_REQ],
            s_val[E84_SIG_ES]
        )
    );

    if (has_prev && prev != val && pos < sizeof(out) - 1) {
        BOOL any_chg = FALSE;
        for (int i = 0; i < E84_SIG_COUNT; i++) {
            int bit_pos = is_16 ? cfg.bit_map_16[i] : cfg.bit_map_8[i];
            if (bit_pos >= 0 && prev_val[i] != s_val[i]) {
                if (!any_chg) {
                    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "  [訊號變化] ");
                    any_chg = TRUE;
                }
                if (pos < sizeof(out) - 32) {
                    pos += (size_t)snprintf(
                        out + pos, sizeof(out) - pos,
                        "%s:%d->%d ",
                        g_sig_meta[i].name, prev_val[i], s_val[i]
                    );
                }
            }
        }
        if (any_chg) {
            pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "\r\n");
        }
    }

    int cs0 = s_val[E84_SIG_CS0];
    int cs1 = s_val[E84_SIG_CS1];
    int l_req = s_val[E84_SIG_L_REQ];
    int u_req = s_val[E84_SIG_U_REQ];
    int busy = s_val[E84_SIG_BUSY];
    int valid = s_val[E84_SIG_VALID];
    int ho_avbl = s_val[E84_SIG_HO_AVBL];

    if (cs0 && cs1 && pos < sizeof(out) - 1) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos,
            "  [共用通道警告] CS_0 與 CS_1 同時為 HIGH，請確認多 Port 共用選擇邏輯是否衝突\r\n");
    } else if (cs0 && pos < sizeof(out) - 1) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos,
            "  [共用通道解析] 目前選中共用通道：CS_0（Port 0 / 群組 A）\r\n");
    } else if (cs1 && pos < sizeof(out) - 1) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos,
            "  [共用通道解析] 目前選中共用通道：CS_1（Port 1 / 群組 B）\r\n");
    }

    if (is_16 && cfg.bit_map_16[E84_SIG_HO_AVBL] >= 0 && pos < sizeof(out) - 1) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos,
            "  [共用/交握狀態] HO_AVBL = %d（%s）\r\n",
            ho_avbl, ho_avbl ? "設備可進行交握" : "設備交握不可用");
    }

    if (l_req && u_req && pos < sizeof(out) - 1) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos,
            "  [互鎖異常提示] L_REQ 與 U_REQ 同時為 HIGH，正常交握下裝載與卸載請求應互斥\r\n");
    }

    if (busy && !valid && pos < sizeof(out) - 1) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos,
            "  [安全/時序提示] BUSY 為 HIGH 但 VALID 為 LOW，請檢查載具到位與交握時序\r\n");
    }

    g_app.prev_word = val;
    g_app.has_prev_word = TRUE;

    post_log_from_worker(out);
}

/* Process ASCII / hex line in TEXT mode */
/* 處理文字模式單行訊息 */
static void process_text_line(char *line) {
    while (*line == ' ' || *line == '\t' || *line == '\r' || *line == '\n') {
        line++;
    }
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t' ||
                       line[len - 1] == '\r' || line[len - 1] == '\n')) {
        line[--len] = '\0';
    }
    if (len == 0) {
        return;
    }

    char *endptr = NULL;
    unsigned long hex_val = strtoul(line, &endptr, 16);
    uint16_t max_val = g_app.cfg.use_16bit ? 0xFFFFu : 0xFFu;
    if (endptr != line && *endptr == '\0' && hex_val <= max_val) {
        emit_e84_word_report((uint16_t)hex_val);
        return;
    }

    SYSTEMTIME st;
    GetLocalTime(&st);

    char out[1024];
    size_t pos = (size_t)snprintf(
        out, sizeof(out),
        "[%02u:%02u:%02u.%03u] MSG: %s\r\n",
        (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond, (unsigned)st.wMilliseconds, line
    );

    if (strstr(line, "CS_0") || strstr(line, "CS0")) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "  [共用解析] 偵測到 CS_0 共用通道訊號\r\n");
    }
    if (strstr(line, "CS_1") || strstr(line, "CS1")) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "  [共用解析] 偵測到 CS_1 共用通道訊號\r\n");
    }
    if (strstr(line, "HO_AVBL")) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "  [共用解析] 偵測到 HO_AVBL 交握可用訊號\r\n");
    }
    if (strstr(line, "L_REQ")) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "  [動作解析] 設備請求裝載 (Load Request)\r\n");
    }
    if (strstr(line, "U_REQ")) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "  [動作解析] 設備請求卸載 (Unload Request)\r\n");
    }
    if (strstr(line, "BUSY")) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "  [狀態解析] 載具移載進行中 (BUSY)\r\n");
    }
    if (strstr(line, "COMPT")) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "  [狀態解析] 移載完成 (COMPLETE)\r\n");
    }
    if (strstr(line, "VALID")) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "  [狀態解析] 交握有效旗標 (VALID)\r\n");
    }

    post_log_from_worker(out);
}

/* Background thread reading COM port stream */
/* 背景執行緒：支援 8-bit BIN、16-bit BIN（Little-Endian）與 TEXT 模式 */
static DWORD WINAPI serial_reader_thread(LPVOID param) {
    int text_mode = (param != NULL) ? 1 : 0;
    g_app.prev_word = 0;
    g_app.has_prev_word = FALSE;
    g_app.line_pos = 0;

    BOOL has_lo_byte = FALSE;
    uint8_t lo_byte = 0;

    while (InterlockedCompareExchange(&g_app.running, 0, 0) != 0) {
        HANDLE hSerial = g_app.hSerial;
        if (hSerial == NULL || hSerial == INVALID_HANDLE_VALUE) {
            break;
        }

        uint8_t buf[256];
        DWORD bytes_read = 0;

        if (!ReadFile(hSerial, buf, sizeof(buf), &bytes_read, NULL)) {
            if (InterlockedCompareExchange(&g_app.running, 0, 0) != 0) {
                post_log_from_worker("[ERR] COM Port reading error or disconnected\r\n");
            }
            break;
        }

        if (bytes_read == 0) {
            continue;
        }

        if (text_mode) {
            for (DWORD i = 0; i < bytes_read; i++) {
                char ch = (char)buf[i];
                if (ch == '\n' || ch == '\r') {
                    if (g_app.line_pos > 0) {
                        g_app.line_buf[g_app.line_pos] = '\0';
                        process_text_line(g_app.line_buf);
                        g_app.line_pos = 0;
                    }
                } else if (g_app.line_pos < sizeof(g_app.line_buf) - 1) {
                    g_app.line_buf[g_app.line_pos++] = ch;
                }
            }
        } else if (g_app.cfg.use_16bit) {
            for (DWORD i = 0; i < bytes_read; i++) {
                if (!has_lo_byte) {
                    lo_byte = buf[i];
                    has_lo_byte = TRUE;
                } else {
                    uint16_t word = (uint16_t)lo_byte | ((uint16_t)buf[i] << 8);
                    has_lo_byte = FALSE;
                    emit_e84_word_report(word);
                }
            }
        } else {
            for (DWORD i = 0; i < bytes_read; i++) {
                emit_e84_word_report((uint16_t)buf[i]);
            }
        }
    }

    return 0;
}

/* Populate bit selector combo (Bit 0..max_bit or Disabled [-1]) */
/* 填入訊號位元腳位選單（支援停用 -1 或 Bit 0..7 / 0..15） */
static void populate_bit_combo(HWND hCombo, BOOL is_16bit, int selected_bit) {
    int max_bit = is_16bit ? 15 : 7;
    SendMessageW(hCombo, CB_RESETCONTENT, 0, 0);

    wchar_t wopt[32];
    _snwprintf(wopt, 31, L"停用 (-1)");
    wopt[31] = L'\0';
    SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)wopt);

    for (int b = 0; b <= max_bit; b++) {
        _snwprintf(wopt, 31, L"Bit %d", b);
        wopt[31] = L'\0';
        SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)wopt);
    }

    int sel_index = 0;
    if (selected_bit >= 0 && selected_bit <= max_bit) {
        sel_index = selected_bit + 1;
    }
    SendMessageW(hCombo, CB_SETCURSEL, (WPARAM)sel_index, 0);
}

static int read_bit_combo(HWND hCombo, BOOL is_16bit) {
    int idx = (int)SendMessageW(hCombo, CB_GETCURSEL, 0, 0);
    int max_bit = is_16bit ? 15 : 7;
    if (idx <= 0) {
        return -1;
    }
    int bit = idx - 1;
    return (bit <= max_bit) ? bit : -1;
}

static void sync_config_dialog_controls(ConfigDialogState *dlg, BOOL is_16bit) {
    dlg->working_cfg.use_16bit = is_16bit;
    SendMessageW(dlg->hRadio8,  BM_SETCHECK, is_16bit ? BST_UNCHECKED : BST_CHECKED, 0);
    SendMessageW(dlg->hRadio16, BM_SETCHECK, is_16bit ? BST_CHECKED : BST_UNCHECKED, 0);

    for (int i = 0; i < E84_SIG_COUNT; i++) {
        int cur_bit = is_16bit ? dlg->working_cfg.bit_map_16[i] : dlg->working_cfg.bit_map_8[i];
        populate_bit_combo(dlg->hComboBits[i], is_16bit, cur_bit);
    }

    if (dlg->hEditHint) {
        const char *hint = is_16bit
            ? "目前為 16-bit 模式（每次讀取 2 bytes，Little-Endian，可選 Bit 0..15 或停用 -1）：\r\n"
              "若在 8-bit 模式下調整了腳位，切換至 16-bit 時會讀取 16-bit 腳位表。"
            : "目前為 8-bit 模式（每次讀取 1 byte，可選 Bit 0..7 或停用 -1）：\r\n"
              "若需使用 Bit 8..15（如 HO_AVBL、ES 或擴充腳位），請切換為 16-bit 模式。";
        wchar_t *whint = utf8_to_wide(hint);
        if (whint) {
            SetWindowTextW(dlg->hEditHint, whint);
            free(whint);
        }
    }
}

static void capture_dialog_bits(ConfigDialogState *dlg) {
    BOOL is_16bit = dlg->working_cfg.use_16bit;
    for (int i = 0; i < E84_SIG_COUNT; i++) {
        int bit = read_bit_combo(dlg->hComboBits[i], is_16bit);
        if (is_16bit) {
            dlg->working_cfg.bit_map_16[i] = bit;
        } else {
            dlg->working_cfg.bit_map_8[i] = bit;
        }
    }
}

static LRESULT CALLBACK ConfigWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ConfigDialogState *dlg = (ConfigDialogState *)(LONG_PTR)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    switch (msg) {
        case WM_CREATE: {
            LPCREATESTRUCTW cs = (LPCREATESTRUCTW)lParam;
            dlg = (ConfigDialogState *)cs->lpCreateParams;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)dlg);

            HINSTANCE hInst = cs->hInstance;
            dlg->hFont = CreateFontW(
                -14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Microsoft JhengHei UI"
            );

            dlg->hRadio8 = CreateWindowExW(
                0, L"BUTTON", L"8-bit mode（1 Byte）",
                WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | WS_GROUP,
                16, 14, 180, 24, hwnd, (HMENU)IDC_CFG_MODE_8BIT, hInst, NULL
            );

            dlg->hRadio16 = CreateWindowExW(
                0, L"BUTTON", L"16-bit mode（2 Bytes）",
                WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON,
                210, 14, 195, 24, hwnd, (HMENU)IDC_CFG_MODE_16BIT, hInst, NULL
            );

            for (int i = 0; i < E84_SIG_COUNT; i++) {
                int col = i / 5;
                int row = i % 5;
                int x = 16 + col * 265;
                int y = 48 + row * 34;

                char lbl_utf8[128];
                snprintf(lbl_utf8, sizeof(lbl_utf8), "%s (%s):", g_sig_meta[i].name, g_sig_meta[i].desc_zh);
                wchar_t *wlbl = utf8_to_wide(lbl_utf8);

                HWND hLbl = CreateWindowExW(
                    0, L"STATIC", wlbl ? wlbl : L"",
                    WS_CHILD | WS_VISIBLE | SS_LEFT,
                    x, y + 4, 165, 20, hwnd, NULL, hInst, NULL
                );
                if (wlbl) {
                    free(wlbl);
                }

                dlg->hComboBits[i] = CreateWindowExW(
                    0, WC_COMBOBOXW, NULL,
                    WS_CHILD | WS_VISIBLE | WS_VSCROLL | CBS_DROPDOWNLIST,
                    x + 170, y, 80, 180, hwnd, (HMENU)(IDC_CFG_BIT_BASE + i), hInst, NULL
                );

                if (dlg->hFont) {
                    SendMessageW(hLbl, WM_SETFONT, (WPARAM)dlg->hFont, TRUE);
                    SendMessageW(dlg->hComboBits[i], WM_SETFONT, (WPARAM)dlg->hFont, TRUE);
                }
            }

            dlg->hEditHint = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"EDIT", NULL,
                WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY,
                16, 224, 520, 48, hwnd, NULL, hInst, NULL
            );

            HWND hReset = CreateWindowExW(
                0, L"BUTTON", L"還原預設",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                16, 282, 105, 28, hwnd, (HMENU)IDC_CFG_BTN_RESET, hInst, NULL
            );

            HWND hApply = CreateWindowExW(
                0, L"BUTTON", L"套用設定",
                WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                326, 282, 100, 28, hwnd, (HMENU)IDC_CFG_BTN_APPLY, hInst, NULL
            );

            HWND hCancel = CreateWindowExW(
                0, L"BUTTON", L"C取消",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                436, 282, 100, 28, hwnd, (HMENU)IDC_CFG_BTN_CANCEL, hInst, NULL
            );

            HWND extras[] = { dlg->hRadio8, dlg->hRadio16, dlg->hEditHint, hReset, hApply, hCancel };
            for (size_t i = 0; i < sizeof(extras) / sizeof(extras[0]); i++) {
                if (dlg->hFont) {
                    SendMessageW(extras[i], WM_SETFONT, (WPARAM)dlg->hFont, TRUE);
                }
            }

            sync_config_dialog_controls(dlg, dlg->working_cfg.use_16bit);
            return 0;
        }

        case WM_COMMAND: {
            if (!dlg) {
                break;
            }
            WORD id = LOWORD(wParam);
            WORD code = HIWORD(wParam);

            if (id == IDC_CFG_MODE_8BIT && code == BN_CLICKED) {
                capture_dialog_bits(dlg);
                sync_config_dialog_controls(dlg, FALSE);
            } else if (id == IDC_CFG_MODE_16BIT && code == BN_CLICKED) {
                capture_dialog_bits(dlg);
                sync_config_dialog_controls(dlg, TRUE);
            } else if (id == IDC_CFG_BTN_RESET && code == BN_CLICKED) {
                BOOL keep_16 = dlg->working_cfg.use_16bit;
                reset_default_pin_config(&dlg->working_cfg);
                sync_config_dialog_controls(dlg, keep_16);
            } else if (id == IDC_CFG_BTN_APPLY && code == BN_CLICKED) {
                capture_dialog_bits(dlg);
                dlg->applied = TRUE;
                DestroyWindow(hwnd);
            } else if (id == IDC_CFG_BTN_CANCEL && code == BN_CLICKED) {
                dlg->applied = FALSE;
                DestroyWindow(hwnd);
            }
            return 0;
        }

        case WM_CLOSE: {
            if (dlg) {
                dlg->applied = FALSE;
            }
            DestroyWindow(hwnd);
            return 0;
        }

        case WM_DESTROY: {
            if (dlg && dlg->hFont) {
                DeleteObject(dlg->hFont);
                dlg->hFont = NULL;
            }
            return 0;
        }
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* Open settings dialog for E84 8-bit/16-bit & bit mappings */
/* 開啟 E84 腳位對應與 8-bit / 16-bit 設定視窗 */
static void open_e84_config_dialog(HWND parent) {
    const wchar_t *dlg_class = L"E84PinConfigDialogClass";
    static BOOL registered = FALSE;
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(parent, GWLP_HINSTANCE);

    if (!registered) {
        WNDCLASSW wc;
        ZeroMemory(&wc, sizeof(wc));
        wc.lpfnWndProc   = ConfigWndProc;
        wc.hInstance     = hInst;
        wc.hCursor       = LoadCursorW(NULL, (LPCWSTR)(ULONG_PTR)IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.lpszClassName = dlg_class;
        RegisterClassW(&wc);
        registered = TRUE;
    }

    ConfigDialogState dlg_state;
    ZeroMemory(&dlg_state, sizeof(dlg_state));
    dlg_state.working_cfg = g_app.cfg;
    dlg_state.applied = FALSE;

    EnableWindow(parent, FALSE);

    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        dlg_class,
        L"E84 pin/mode setup",
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, 562, 355,
        parent, NULL, hInst, &dlg_state
    );

    if (!hDlg) {
        EnableWindow(parent, TRUE);
        return;
    }

    ShowWindow(hDlg, SW_SHOW);
    UpdateWindow(hDlg);

    MSG msg;
    while (IsWindow(hDlg) && GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);

    if (dlg_state.applied) {
        g_app.cfg = dlg_state.working_cfg;
        g_app.has_prev_word = FALSE;

        char summary[1024];
        size_t pos = (size_t)snprintf(
            summary, sizeof(summary),
            "[INFO] E84 config：mode=%s | ",
            g_app.cfg.use_16bit ? "16-bit (2 Bytes)" : "8-bit (1 Byte)"
        );
        for (int i = 0; i < E84_SIG_COUNT; i++) {
            int b = g_app.cfg.use_16bit ? g_app.cfg.bit_map_16[i] : g_app.cfg.bit_map_8[i];
            if (b >= 0 && pos < sizeof(summary) - 24) {
                pos += (size_t)snprintf(summary + pos, sizeof(summary) - pos, "%s=b%d ", g_sig_meta[i].name, b);
            }
        }
        snprintf(summary + pos, sizeof(summary) - pos, "\r\n");
        append_gui_log_utf8(summary);
    }
}

static void populate_baud_combo(HWND hCombo) {
    const char *bauds[] = { "9600", "19200", "38400", "57600", "115200", "230400" };
    for (size_t i = 0; i < sizeof(bauds) / sizeof(bauds[0]); i++) {
        wchar_t *wbaud = utf8_to_wide(bauds[i]);
        if (wbaud) {
            SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)wbaud);
            free(wbaud);
        }
    }
    //SendMessageW(hCombo, CB_SETCURSEL, 5, 0); // 230400
    //SendMessageW(hCombo, CB_SETCURSEL, 4, 0); // 115200
	SendMessageW(hCombo, CB_SETCURSEL, 0, 0); // 9600 default baud rate
}

static void populate_mode_combo(HWND hCombo) {
    const char *modes[] = { "BIN (8/16-bit)", "TEXT (ASCII / Hex)" };
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        wchar_t *wmode = utf8_to_wide(modes[i]);
        if (wmode) {
            SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)wmode);
            free(wmode);
        }
    }
    SendMessageW(hCombo, CB_SETCURSEL, 0, 0);
}

static void disconnect_serial(void) {
    InterlockedExchange(&g_app.running, 0);
    InterlockedExchange(&g_app.connected, 0);

    if (g_app.hSerial != NULL && g_app.hSerial != INVALID_HANDLE_VALUE) {
        CloseHandle(g_app.hSerial);
        g_app.hSerial = INVALID_HANDLE_VALUE;
    }

    if (g_app.hThread != NULL) {
        WaitForSingleObject(g_app.hThread, 1500);
        CloseHandle(g_app.hThread);
        g_app.hThread = NULL;
    }

    if (g_app.hBtnConnect) {
        SetWindowTextW(g_app.hBtnConnect, L"連線/Connect");
    }
    append_gui_log_utf8("[INFO] closed COM Port\r\n");
}

static void connect_serial(void) {
    wchar_t wport[64] = {0};
    wchar_t wbaud[32] = {0};
    GetWindowTextW(g_app.hComboPort, wport, 64);
    GetWindowTextW(g_app.hComboBaud, wbaud, 32);

    char port_utf8[64] = {0};
    char baud_utf8[32] = {0};
    wide_to_utf8(wport, port_utf8, sizeof(port_utf8));
    wide_to_utf8(wbaud, baud_utf8, sizeof(baud_utf8));

    if (port_utf8[0] == '\0') {
        append_gui_log_utf8("[WARN] select COM Port\r\n");
        return;
    }

    DWORD baud_rate = (DWORD)strtoul(baud_utf8, NULL, 10);
    if (baud_rate == 0) {
        //baud_rate = 115200;
		baud_rate = 9600;
    }

    int mode_idx = (int)SendMessageW(g_app.hComboMode, CB_GETCURSEL, 0, 0);
    int text_mode = (mode_idx == 1) ? 1 : 0;

    HANDLE hSerial = open_serial_port(port_utf8, baud_rate);
    if (hSerial == INVALID_HANDLE_VALUE) {
        char err_msg[256];
        snprintf(err_msg, sizeof(err_msg),
                 "[ERR] open failed %s（鮑率 %lu），check USB or BT COM Port whether occuppied\r\n",
                 port_utf8, (unsigned long)baud_rate);
        append_gui_log_utf8(err_msg);
        return;
    }

    g_app.hSerial = hSerial;
    InterlockedExchange(&g_app.running, 1);
    InterlockedExchange(&g_app.connected, 1);

    g_app.hThread = CreateThread(
        NULL,
        0,
        serial_reader_thread,
        (LPVOID)(text_mode ? (void *)1 : NULL),
        0,
        NULL
    );

    if (g_app.hThread == NULL) {
        CloseHandle(g_app.hSerial);
        g_app.hSerial = INVALID_HANDLE_VALUE;
        InterlockedExchange(&g_app.running, 0);
        InterlockedExchange(&g_app.connected, 0);
        append_gui_log_utf8("[ERR] reading thread failed\r\n");
        return;
    }

    SetWindowTextW(g_app.hBtnConnect, L"斷線/Disconnect");

    char info_msg[256];
    snprintf(info_msg, sizeof(info_msg),
             "[INFO] connected %s（Baud=%lu, Mode=%s, BitWidth=%s）\r\n",
             port_utf8, (unsigned long)baud_rate,
             text_mode ? "TEXT" : "BIN",
             g_app.cfg.use_16bit ? "16-bit" : "8-bit");
    append_gui_log_utf8(info_msg);
}

static void layout_controls(int width, int height) {
    const int margin = 10;
    const int top_h  = 28;

    MoveWindow(g_app.hComboPort,  margin,        margin, 90,  220, TRUE);
    MoveWindow(g_app.hBtnRefresh, margin + 96,   margin, 95,  top_h, TRUE);
    MoveWindow(g_app.hComboBaud,  margin + 197,  margin, 88,  220, TRUE);
    MoveWindow(g_app.hComboMode,  margin + 291,  margin, 155, 220, TRUE);
    MoveWindow(g_app.hBtnConfig,  margin + 452,  margin, 115, top_h, TRUE);
    MoveWindow(g_app.hBtnConnect, margin + 573,  margin, 120, top_h, TRUE);
    MoveWindow(g_app.hBtnClear,   margin + 699,  margin, 90,  top_h, TRUE);

    int edit_top = margin + top_h + 10;
    int edit_w = (width > margin * 2) ? (width - margin * 2) : 100;
    int edit_h = (height > edit_top + margin) ? (height - edit_top - margin) : 100;
    MoveWindow(g_app.hEditOut, margin, edit_top, edit_w, edit_h, TRUE);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            g_app.hFont = CreateFontW(
                -15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Microsoft JhengHei UI"
            );

            HINSTANCE hInst = ((LPCREATESTRUCTW)lParam)->hInstance;

            g_app.hComboPort = CreateWindowExW(
                0, WC_COMBOBOXW, NULL,
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | CBS_DROPDOWNLIST,
                0, 0, 0, 0, hwnd, (HMENU)IDC_COMBO_PORT, hInst, NULL
            );

            g_app.hBtnRefresh = CreateWindowExW(
                0, L"BUTTON", L"重新整理",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                0, 0, 0, 0, hwnd, (HMENU)IDC_BTN_REFRESH, hInst, NULL
            );

            g_app.hComboBaud = CreateWindowExW(
                0, WC_COMBOBOXW, NULL,
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | CBS_DROPDOWNLIST,
                0, 0, 0, 0, hwnd, (HMENU)IDC_COMBO_BAUD, hInst, NULL
            );

            g_app.hComboMode = CreateWindowExW(
                0, WC_COMBOBOXW, NULL,
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | CBS_DROPDOWNLIST,
                0, 0, 0, 0, hwnd, (HMENU)IDC_COMBO_MODE, hInst, NULL
            );

            g_app.hBtnConfig = CreateWindowExW(
                0, L"BUTTON", L"腳位/16-bit設定",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                0, 0, 0, 0, hwnd, (HMENU)IDC_BTN_CONFIG, hInst, NULL
            );

            g_app.hBtnConnect = CreateWindowExW(
                0, L"BUTTON", L"連線/Connect",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                0, 0, 0, 0, hwnd, (HMENU)IDC_BTN_CONNECT, hInst, NULL
            );

            g_app.hBtnClear = CreateWindowExW(
                0, L"BUTTON", L"清除/Clear",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                0, 0, 0, 0, hwnd, (HMENU)IDC_BTN_CLEAR, hInst, NULL
            );

            g_app.hEditOut = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"EDIT", NULL,
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL |
                ES_MULTILINE | ES_AUTOVSCROLL | ES_AUTOHSCROLL | ES_READONLY,
                0, 0, 0, 0, hwnd, (HMENU)IDC_EDIT_OUTPUT, hInst, NULL
            );

            HWND ctrls[] = {
                g_app.hComboPort, g_app.hBtnRefresh, g_app.hComboBaud,
                g_app.hComboMode, g_app.hBtnConfig, g_app.hBtnConnect,
                g_app.hBtnClear, g_app.hEditOut
            };
            for (size_t i = 0; i < sizeof(ctrls) / sizeof(ctrls[0]); i++) {
                if (g_app.hFont) {
                    SendMessageW(ctrls[i], WM_SETFONT, (WPARAM)g_app.hFont, TRUE);
                }
            }

            populate_baud_combo(g_app.hComboBaud);
            populate_mode_combo(g_app.hComboMode);

            append_gui_log_utf8(
                "E84 Monitor Ready | configable | support 8/16 bit mode\r\n"
            );
            refresh_com_ports(TRUE);
            return 0;
        }

        case WM_SIZE: {
            layout_controls(LOWORD(lParam), HIWORD(lParam));
            return 0;
        }

        case WM_COMMAND: {
            switch (LOWORD(wParam)) {
                case IDC_BTN_REFRESH:
                    refresh_com_ports(TRUE);
                    break;
                case IDC_BTN_CONFIG:
                    open_e84_config_dialog(hwnd);
                    break;
                case IDC_BTN_CONNECT:
                    if (InterlockedCompareExchange(&g_app.connected, 0, 0) != 0) {
                        disconnect_serial();
                    } else {
                        connect_serial();
                    }
                    break;
                case IDC_BTN_CLEAR:
                    SetWindowTextW(g_app.hEditOut, L"");
                    break;
            }
            return 0;
        }

        case WM_APP_E84_LOG: {
            char *utf8_msg = (char *)lParam;
            if (utf8_msg) {
                append_gui_log_utf8(utf8_msg);
                free(utf8_msg);
            }
            return 0;
        }

        case WM_DESTROY: {
            disconnect_serial();
            if (g_app.hFont) {
                DeleteObject(g_app.hFont);
                g_app.hFont = NULL;
            }
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    (void)hPrevInstance;
    (void)lpCmdLine;

    ZeroMemory(&g_app, sizeof(g_app));
    g_app.hSerial = INVALID_HANDLE_VALUE;
    reset_default_pin_config(&g_app.cfg);

    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC  = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    const wchar_t *class_name = L"E84GuiMonitor32ConfigClass";
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInstance;
    wc.hCursor       = LoadCursorW(NULL, (LPCWSTR)(ULONG_PTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = class_name;

    RegisterClassW(&wc);

    g_app.hMain = CreateWindowExW(
        0,
        class_name,
        L"SEMI E84 Monitor（8/16-bit & Pin Config）",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 825, 565,
        NULL, NULL, hInstance, NULL
    );

    if (g_app.hMain == NULL) {
        return 1;
    }

    ShowWindow(g_app.hMain, nCmdShow);
    UpdateWindow(g_app.hMain);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    return (int)msg.wParam;
}