#include "display_sink.h"
#include "resource.h"
#include "win.h"

#include <wchar.h>
#include <windowsx.h>

enum { EVENT_CAPACITY = 128, DEFAULT_WIDTH = 1050, DEFAULT_HEIGHT = 760 };

typedef struct {
    DDisplay base;
    HWND window;
    UINT dpi;
    HICON icon, small_icon;
    HCURSOR hand_cursor;
    bool link_cursor, tracking_mouse;
    int width, height;
    uint32_t *pixels;
    DEvent events[EVENT_CAPACITY];
    size_t head, count;
    unsigned high_surrogate;
    int wheel;
    bool double_clicked;
    DWORD double_click_time;
    int double_click_x, double_click_y;
} WinDisplay;

static void enqueue(WinDisplay *display, DEvent event)
{
    if (display->count && (event.kind == D_EVENT_POINTER_MOVE || event.kind == D_EVENT_RESIZE)) {
        size_t previous = (display->head + display->count - 1) % EVENT_CAPACITY;
        if (display->events[previous].kind == event.kind) {
            display->events[previous] = event;
            return;
        }
    }
    if (display->count == EVENT_CAPACITY) {
        if (event.kind != D_EVENT_QUIT) return;
        display->head = (display->head + 1) % EVENT_CAPACITY;
        --display->count;
    }
    display->events[(display->head + display->count++) % EVENT_CAPACITY] = event;
}

static void resize(WinDisplay *display, int width, int height)
{
    if (width <= 0 || height <= 0 || (width == display->width && height == display->height))
        return;
    uint32_t *pixels = calloc((size_t)width * (size_t)height, sizeof(*pixels));
    if (!pixels) return;
    free(display->pixels);
    display->pixels = pixels;
    display->width = width;
    display->height = height;
    enqueue(display, (DEvent){.kind = D_EVENT_RESIZE});
}

static UINT window_dpi(HWND window)
{
    /* The per-window DPI APIs arrived in Windows 10 version 1607. */
    UINT (WINAPI *get_dpi)(HWND) =
        (UINT (WINAPI *)(HWND))GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    if (get_dpi) return get_dpi(window);
    HDC dc = GetDC(window);
    if (!dc) return D_DISPLAY_BASE_DPI;
    UINT dpi = (UINT)GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(window, dc);
    return dpi;
}

static void set_window_icon(HWND window, HICON *current, WPARAM kind, int width, int height)
{
    HICON icon = LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDI_DISTILL),
                            IMAGE_ICON, width, height, 0);
    if (!icon) return;
    SendMessageW(window, WM_SETICON, kind, (LPARAM)icon);
    if (*current) DestroyIcon(*current);
    *current = icon;
}

static void update_icons(WinDisplay *display, HWND window)
{
    int (WINAPI *metric)(int, UINT) =
        (int (WINAPI *)(int, UINT))GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetSystemMetricsForDpi");
    UINT dpi = display->dpi;
    set_window_icon(window, &display->icon, ICON_BIG,
                    metric ? metric(SM_CXICON, dpi) : GetSystemMetrics(SM_CXICON),
                    metric ? metric(SM_CYICON, dpi) : GetSystemMetrics(SM_CYICON));
    set_window_icon(window, &display->small_icon, ICON_SMALL,
                    metric ? metric(SM_CXSMICON, dpi) : GetSystemMetrics(SM_CXSMICON),
                    metric ? metric(SM_CYSMICON, dpi) : GetSystemMetrics(SM_CYSMICON));
}

static void initial_size(HWND window, int width, int height, UINT dpi, bool use_default_size)
{
    if (use_default_size) {
        width = MulDiv(width, (int)dpi, D_DISPLAY_BASE_DPI);
        height = MulDiv(height, (int)dpi, D_DISPLAY_BASE_DPI);
    }
    RECT frame = {0, 0, width, height};
    BOOL (WINAPI *adjust)(LPRECT, DWORD, BOOL, DWORD, UINT) =
        (BOOL (WINAPI *)(LPRECT, DWORD, BOOL, DWORD, UINT))
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi");
    if (!adjust || !adjust(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi))
        AdjustWindowRectEx(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0);
    width = frame.right - frame.left;
    height = frame.bottom - frame.top;
    UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE;
    int x = 0, y = 0;
    MONITORINFO monitor = {.cbSize = sizeof(monitor)};
    RECT current;
    if (use_default_size && GetWindowRect(window, &current) &&
        GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) {
        RECT work = monitor.rcWork;
        if (width > work.right - work.left) width = work.right - work.left;
        if (height > work.bottom - work.top) height = work.bottom - work.top;
        x = current.left > work.right - width ? work.right - width : current.left;
        y = current.top > work.bottom - height ? work.bottom - height : current.top;
        if (x < work.left) x = work.left;
        if (y < work.top) y = work.top;
        flags &= ~SWP_NOMOVE;
    }
    SetWindowPos(window, NULL, x, y, width, height, flags);
}

static unsigned modifiers(void)
{
    return (GetKeyState(VK_SHIFT) < 0 ? D_MOD_SHIFT : 0) |
           (GetKeyState(VK_CONTROL) < 0 ? D_MOD_CTRL : 0) |
           (GetKeyState(VK_MENU) < 0 ? D_MOD_ALT : 0);
}

static DKey translate_key(WPARAM key)
{
    if (key >= VK_F1 && key <= VK_F12) return (DKey)(D_KEY_F1 + key - VK_F1);
    switch (key) {
    case VK_RETURN: return D_KEY_ENTER;
    case VK_TAB: return D_KEY_TAB;
    case VK_ESCAPE: return D_KEY_ESCAPE;
    case VK_BACK: return D_KEY_BACKSPACE;
    case VK_DELETE: return D_KEY_DELETE;
    case VK_INSERT: return D_KEY_INSERT;
    case VK_UP: return D_KEY_UP;
    case VK_DOWN: return D_KEY_DOWN;
    case VK_LEFT: return D_KEY_LEFT;
    case VK_RIGHT: return D_KEY_RIGHT;
    case VK_HOME: return D_KEY_HOME;
    case VK_END: return D_KEY_END;
    case VK_PRIOR: return D_KEY_PAGE_UP;
    case VK_NEXT: return D_KEY_PAGE_DOWN;
    default: return D_KEY_NONE;
    }
}

static void character(WinDisplay *display, unsigned value)
{
    if (value >= 0xd800 && value <= 0xdbff) {
        display->high_surrogate = value;
        return;
    }
    unsigned high = display->high_surrogate;
    display->high_surrogate = 0;
    if (value >= 0xdc00 && value <= 0xdfff) {
        if (!high) return;
        value = 0x10000 + ((high - 0xd800) << 10) + value - 0xdc00;
    }
    if (value >= 0x20 && value != 0x7f)
        enqueue(display, (DEvent){.kind = D_EVENT_KEY, .key = D_KEY_CHAR,
                                  .mods = modifiers(), .codepoint = value});
}

static void paint(WinDisplay *display, HWND window)
{
    PAINTSTRUCT update;
    HDC dc = BeginPaint(window, &update);
    if (display->pixels) {
        BITMAPINFO bitmap = {0};
        bitmap.bmiHeader.biSize = sizeof(bitmap.bmiHeader);
        bitmap.bmiHeader.biWidth = display->width;
        bitmap.bmiHeader.biHeight = -display->height;
        bitmap.bmiHeader.biPlanes = 1;
        bitmap.bmiHeader.biBitCount = 32;
        bitmap.bmiHeader.biCompression = BI_RGB;
        SetDIBitsToDevice(dc, 0, 0, (DWORD)display->width, (DWORD)display->height, 0, 0, 0,
                          (UINT)display->height, display->pixels, &bitmap, DIB_RGB_COLORS);
    }
    EndPaint(window, &update);
}

static unsigned left_clicks(WinDisplay *display, UINT message, int x, int y)
{
    DWORD time = (DWORD)GetMessageTime();
    if (message == WM_LBUTTONDBLCLK) {
        display->double_clicked = true;
        display->double_click_time = time;
        display->double_click_x = x;
        display->double_click_y = y;
        return 2;
    }
    bool triple = display->double_clicked && time - display->double_click_time <= GetDoubleClickTime() &&
                  abs(x - display->double_click_x) <= GetSystemMetrics(SM_CXDOUBLECLK) / 2 &&
                  abs(y - display->double_click_y) <= GetSystemMetrics(SM_CYDOUBLECLK) / 2;
    display->double_clicked = false;
    return triple ? 3 : 1;
}

static void set_link_cursor(DDisplay *base, bool over_link)
{
    WinDisplay *display = (WinDisplay *)base;
    if (display->link_cursor == over_link) return;
    display->link_cursor = over_link;
    /* A scroll or relayout can change the link under a stationary pointer. */
    POINT point;
    HWND window = display->window;
    if (GetCursorPos(&point) && WindowFromPoint(point) == window) {
        LRESULT hit = SendMessageW(window, WM_NCHITTEST, 0, MAKELPARAM(point.x, point.y));
        SendMessageW(window, WM_SETCURSOR, (WPARAM)window,
                     MAKELPARAM(hit, hit == HTCLIENT ? WM_MOUSEMOVE : WM_NCMOUSEMOVE));
    }
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    WinDisplay *display = (WinDisplay *)GetWindowLongPtrW(window, GWLP_USERDATA);
    if (message == WM_NCCREATE) {
        const CREATESTRUCTW *create = (const CREATESTRUCTW *)lparam;
        SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)create->lpCreateParams);
        return TRUE;
    }
    if (!display) return DefWindowProcW(window, message, wparam, lparam);
    switch (message) {
    case WM_CLOSE:
        enqueue(display, (DEvent){.kind = D_EVENT_QUIT});
        return 0;
    case WM_DPICHANGED: {
        const RECT *suggested = (const RECT *)lparam;
        display->dpi = LOWORD(wparam);
        SetWindowPos(window, NULL, suggested->left, suggested->top,
                     suggested->right - suggested->left, suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        update_icons(display, window);
        enqueue(display, (DEvent){.kind = D_EVENT_RESIZE});
        return 0;
    }
    case WM_SIZE:
        if (wparam != SIZE_MINIMIZED) resize(display, LOWORD(lparam), HIWORD(lparam));
        return 0;
    case WM_PAINT:
        paint(display, window);
        return 0;
    case WM_ERASEBKGND:
        return TRUE;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        unsigned mods = modifiers();
        if (message == WM_SYSKEYDOWN && wparam == VK_F4 && (mods & D_MOD_ALT)) break;
        DKey key = translate_key(wparam);
        if (key != D_KEY_NONE) {
            enqueue(display, (DEvent){.kind = D_EVENT_KEY, .key = key, .mods = mods});
            return 0;
        }
        if ((mods & (D_MOD_CTRL | D_MOD_ALT)) == D_MOD_CTRL && wparam >= 'A' && wparam <= 'Z') {
            enqueue(display, (DEvent){.kind = D_EVENT_KEY, .key = D_KEY_CHAR, .mods = mods,
                                      .codepoint = (uint32_t)wparam + ('a' - 'A')});
            return 0;
        }
        break;
    }
    case WM_CHAR:
    case WM_SYSCHAR:
        character(display, (unsigned)wparam);
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lparam) == HTCLIENT && display->link_cursor && display->hand_cursor) {
            SetCursor(display->hand_cursor);
            return TRUE;
        }
        break;
    case WM_MOUSEMOVE: {
        POINT point = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        RECT client;
        if (!display->tracking_mouse && GetClientRect(window, &client) && PtInRect(&client, point)) {
            TRACKMOUSEEVENT track = {.cbSize = sizeof(track), .dwFlags = TME_LEAVE, .hwndTrack = window};
            display->tracking_mouse = TrackMouseEvent(&track);
        }
        enqueue(display, (DEvent){.kind = D_EVENT_POINTER_MOVE,
                                  .x = point.x, .y = point.y});
        return 0;
    }
    case WM_MOUSELEAVE:
        display->tracking_mouse = false;
        set_link_cursor(&display->base, false);
        enqueue(display, (DEvent){.kind = D_EVENT_POINTER_LEAVE});
        return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: {
        bool left_down = message == WM_LBUTTONDOWN || message == WM_LBUTTONDBLCLK;
        int button = left_down || message == WM_LBUTTONUP ? D_BUTTON_LEFT
                   : message == WM_MBUTTONDOWN || message == WM_MBUTTONUP ? D_BUTTON_MIDDLE
                   : D_BUTTON_RIGHT;
        bool down = left_down || message == WM_MBUTTONDOWN || message == WM_RBUTTONDOWN;
        int x = GET_X_LPARAM(lparam), y = GET_Y_LPARAM(lparam);
        enqueue(display, (DEvent){.kind = D_EVENT_POINTER_BUTTON, .mods = modifiers(),
                                  .x = x, .y = y, .button = button, .pressed = down,
                                  .clicks = left_down ? left_clicks(display, message, x, y) : 0});
        if (left_down) SetCapture(window);
        if (message == WM_LBUTTONUP && GetCapture() == window) ReleaseCapture();
        return 0;
    }
    case WM_CAPTURECHANGED:
        enqueue(display, (DEvent){.kind = D_EVENT_POINTER_CANCEL});
        return 0;
    case WM_MOUSEWHEEL: {
        display->wheel += GET_WHEEL_DELTA_WPARAM(wparam);
        int steps = display->wheel / WHEEL_DELTA;
        display->wheel %= WHEEL_DELTA;
        if (steps) enqueue(display, (DEvent){.kind = D_EVENT_SCROLL, .mods = modifiers(),
                                             .lines = -3 * steps});
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

static DDisplayMode mode(const DDisplay *base)
{
    const WinDisplay *display = (const WinDisplay *)base;
    return (DDisplayMode){.width = display->width, .height = display->height,
                          .stride = display->width * 4, .cell_width = 1, .cell_height = 1,
                          .dpi = (int)display->dpi};
}

static size_t handles(DDisplay *base, int *list, size_t capacity)
{
    /* d_poll already waits on the current thread's window message queue. */
    (void)base; (void)list; (void)capacity;
    return 0;
}

static int wait_ms(DDisplay *base)
{
    return ((WinDisplay *)base)->count ? 0 : -1;
}

static bool next_event(DDisplay *base, DEvent *event)
{
    WinDisplay *display = (WinDisplay *)base;
    MSG message;
    while (!display->count && PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
        if (message.message == WM_QUIT) {
            *event = (DEvent){.kind = D_EVENT_QUIT};
            return true;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (!display->count) return false;
    *event = display->events[display->head];
    display->head = (display->head + 1) % EVENT_CAPACITY;
    --display->count;
    return true;
}

static void present(DDisplay *base, const uint32_t *pixels, int stride,
                    const DRenderRect *damage, size_t damage_count)
{
    WinDisplay *display = (WinDisplay *)base;
    if (!damage_count) return;
    d_display_copy(display->pixels, display->width * 4, display->width, display->height,
                   pixels, stride, damage, damage_count);
    InvalidateRect(display->window, NULL, FALSE);
}

static void report(DDisplay *base, bool busy, const char *state, const char *title)
{
    (void)state;
    WinDisplay *display = (WinDisplay *)base;
    const char *prefix = busy ? "Loading - " : "";
    char *caption = d_cat2(prefix, title ? title : "");
    wchar_t *wide = d_win_wide(caption);
    if (wide) {
        wchar_t old[512] = {0};
        GetWindowTextW(display->window, old, sizeof(old) / sizeof(*old));
        if (wcscmp(old, wide)) SetWindowTextW(display->window, wide);
    }
    free(wide);
    free(caption);
}

static char *clipboard_get(DDisplay *base)
{
    WinDisplay *display = (WinDisplay *)base;
    if (!OpenClipboard(display->window)) return NULL;
    char *text = NULL;
    HGLOBAL data = GetClipboardData(CF_UNICODETEXT);
    if (data) {
        const wchar_t *wide = GlobalLock(data);
        if (wide) {
            if (wmemchr(wide, L'\0', GlobalSize(data) / sizeof(*wide))) text = d_win_utf8(wide);
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    return text;
}

static bool clipboard_set(DDisplay *base, const char *text)
{
    WinDisplay *display = (WinDisplay *)base;
    wchar_t *wide = d_win_wide(text);
    if (!wide) return false;
    size_t bytes = (wcslen(wide) + 1) * sizeof(*wide);
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, bytes);
    void *buffer = data ? GlobalLock(data) : NULL;
    bool copied = false;
    if (buffer) {
        memcpy(buffer, wide, bytes);
        GlobalUnlock(data);
        if (OpenClipboard(display->window)) {
            copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data);
            CloseClipboard();
        }
    }
    if (data && !copied) GlobalFree(data);
    free(wide);
    return copied;
}

static DTextEditCommand edit_menu(DDisplay *base, int x, int y, bool selected, bool has_text, bool editable)
{
    WinDisplay *display = (WinDisplay *)base;
    POINT point = {x, y};
    if (!ClientToScreen(display->window, &point)) return D_EDIT_NONE;
    HMENU menu = CreatePopupMenu();
    if (!menu) return D_EDIT_NONE;
    UINT selection = selected ? MF_ENABLED : MF_GRAYED;
    if (editable) AppendMenuW(menu, selection, D_EDIT_CUT, L"Cu&t\tCtrl+X");
    AppendMenuW(menu, selection, D_EDIT_COPY, L"&Copy\tCtrl+C");
    if (editable) {
        UINT paste = IsClipboardFormatAvailable(CF_UNICODETEXT) ? MF_ENABLED : MF_GRAYED;
        AppendMenuW(menu, paste, D_EDIT_PASTE, L"&Paste\tCtrl+V");
        AppendMenuW(menu, selection, D_EDIT_DELETE, L"&Delete\tDel");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, has_text ? MF_ENABLED : MF_GRAYED, D_EDIT_SELECT_ALL, L"Select &All\tCtrl+A");
    int command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                 point.x, point.y, 0, display->window, NULL);
    DestroyMenu(menu);
    return (DTextEditCommand)command;
}

static void close_window(DDisplay *base)
{
    WinDisplay *display = (WinDisplay *)base;
    if (display->window) DestroyWindow(display->window);
    if (display->small_icon) DestroyIcon(display->small_icon);
    if (display->icon) DestroyIcon(display->icon);
    free(display->pixels);
    free(display);
}

static const DDisplayOps ops = {
    .mode = mode, .handles = handles, .wait_ms = wait_ms, .next_event = next_event,
    .present = present, .report = report, .close = close_window,
    .set_link_cursor = set_link_cursor, .clipboard_get = clipboard_get,
    .clipboard_set = clipboard_set, .edit_menu = edit_menu,
};

DDisplay *d_display_open(const char *spec, char **error)
{
    if (error) *error = NULL;
    if (spec && d_starts(spec, "memory:")) return d_display_memory_open(spec, error);
    int width = DEFAULT_WIDTH, height = DEFAULT_HEIGHT;
    bool use_default_size = !spec || !strcmp(spec, "windows");
    if (!use_default_size &&
        (!d_starts(spec, "windows:") || !d_display_parse_size(spec + 8, &width, &height) ||
         width > 16384 || height > 16384)) {
        if (error) *error = d_strdup("display must be windows[:WxH] or memory:WxH");
        return NULL;
    }
    HINSTANCE instance = GetModuleHandleW(NULL);
    WNDCLASSEXW type = {
        .cbSize = sizeof(type), .style = CS_DBLCLKS, .lpfnWndProc = window_proc, .hInstance = instance,
        .hCursor = LoadCursor(NULL, IDC_ARROW),
        .lpszClassName = L"DistillReaderWindow"
    };
    if (!RegisterClassExW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        d_win_error(error, "could not register the Distill window", GetLastError());
        return NULL;
    }
    WinDisplay *display = d_xcalloc(1, sizeof(*display));
    display->base.ops = &ops;
    display->hand_cursor = LoadCursor(NULL, IDC_HAND);
    display->window = CreateWindowExW(0, type.lpszClassName, L"Distill", WS_OVERLAPPEDWINDOW,
                                      CW_USEDEFAULT, CW_USEDEFAULT, 0, 0,
                                      NULL, NULL, instance, display);
    if (!display->window) {
        d_win_error(error, "could not open the Distill window", GetLastError());
        close_window(&display->base);
        return NULL;
    }
    display->dpi = window_dpi(display->window);
    if (!display->dpi) display->dpi = D_DISPLAY_BASE_DPI;
    initial_size(display->window, width, height, display->dpi, use_default_size);
    update_icons(display, display->window);
    RECT client = {0};
    GetClientRect(display->window, &client);
    resize(display, client.right, client.bottom);
    if (!display->pixels) {
        if (error) *error = d_strdup("could not allocate the Distill window buffer");
        close_window(&display->base);
        return NULL;
    }
    ShowWindow(display->window, SW_SHOW);
    return &display->base;
}

void d_display_emergency_restore(void) {}
