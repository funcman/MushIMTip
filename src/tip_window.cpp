#include "tip_window.h"

namespace mushimtip {

namespace {

constexpr wchar_t kClassName[] = L"MushIMTipTipWindow";

// Design metrics at 96 DPI, scaled with the window DPI.
constexpr int kTipWidth   = 40;
constexpr int kTipHeight  = 22;
constexpr int kTipOffsetX = 8; // gap between caret and tip
constexpr int kTipOffsetY = 4;

HFONT CreateTipFont(int pixelHeight) {
    // 灰度抗锯齿而不是 ClearType：白字画在红 / 蓝底上，ClearType 的子像素彩边
    // 一侧亮一侧暗，字看起来整体偏向一侧。
    return CreateFontW(-pixelHeight, 0, 0, 0, FW_SEMIBOLD,
                       FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS,
                       L"Microsoft YaHei UI");
}

// 量出字形本身（墨迹）的外接框，相对基线原点（x 向右、y 向下）。
// 做法：把字符画到一张临时 DIB 上再扫描像素。GetGlyphOutline 返回的单位和符号
// 随 SDK、字号而变，直接量实际画出来的像素最可靠。
bool MeasureInkBox(HDC hdc, wchar_t ch, int fontH, COLORREF bgColor, RECT* ink) {
    const int size = fontH * 3 + 4;
    const int ox = size / 2;
    const int oy = size * 2 / 3;

    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP dib = nullptr;
    void* bits = nullptr;
    if (mem) {
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(bmi.bmiHeader);
        bmi.bmiHeader.biWidth       = size;
        bmi.bmiHeader.biHeight      = -size; // top-down rows
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    }
    ReleaseDC(nullptr, screen);
    if (!mem || !dib || !bits) {
        if (dib) DeleteObject(dib);
        if (mem) DeleteDC(mem);
        return false;
    }
    HGDIOBJ oldBitmap = SelectObject(mem, dib);
    HGDIOBJ oldFont = SelectObject(mem, GetCurrentObject(hdc, OBJ_FONT));
    // 底色与最终画面一致：抗锯齿的边缘权重随背景而变，量出来的框才和画出来的一样。
    RECT all{ 0, 0, size, size };
    HBRUSH brush = CreateSolidBrush(bgColor);
    FillRect(mem, &all, brush);
    DeleteObject(brush);
    SetBkMode(mem, TRANSPARENT); // 否则字形所在的格子会被背景色填满，量出来的是格子不是墨迹
    SetTextColor(mem, RGB(0xFF, 0xFF, 0xFF));
    SetTextAlign(mem, TA_LEFT | TA_BASELINE);
    ExtTextOutW(mem, ox, oy, 0, nullptr, &ch, 1, nullptr);

    // 与底色相差超过 5% 覆盖度的像素算墨迹，忽略极淡的抗锯齿边缘。
    const int bgR = GetRValue(bgColor), bgG = GetGValue(bgColor), bgB = GetBValue(bgColor);
    int headroom = 255 - bgR;
    if (255 - bgG > headroom) headroom = 255 - bgG;
    if (255 - bgB > headroom) headroom = 255 - bgB;
    const int threshold = headroom / 20;
    int left = size, top = size, right = -1, bottom = -1;
    const auto* px = static_cast<const BYTE*>(bits);
    for (int y = 0; y < size; ++y) {
        const BYTE* row = px + static_cast<size_t>(y) * size * 4;
        for (int x = 0; x < size; ++x) {
            const BYTE b = row[x * 4], g = row[x * 4 + 1], r = row[x * 4 + 2];
            const int dr = r - bgR, dg = g - bgG, db = b - bgB;
            if ((dr < 0 ? -dr : dr) > threshold || (dg < 0 ? -dg : dg) > threshold ||
                (db < 0 ? -db : db) > threshold) {
                if (x < left)   left = x;
                if (x > right)  right = x;
                if (y < top)    top = y;
                if (y > bottom) bottom = y;
            }
        }
    }

    SelectObject(mem, oldFont);
    SelectObject(mem, oldBitmap);
    DeleteObject(dib);
    DeleteDC(mem);

    if (right < 0)
        return false;
    *ink = RECT{ left - ox, top - oy, right + 1 - ox, bottom + 1 - oy };
    return true;
}

// 把单个字符的墨迹框（字形本身的外接矩形）居中画进 w×h 的区域。
// DrawText 的 DT_CENTER / DT_VCENTER 居中的是步进宽度和行高，字形在两者里都有
// 偏移，字符越大偏得越多。
void DrawGlyphCentered(HDC hdc, wchar_t ch, int w, int h, int fontH, COLORREF bgColor) {
    RECT ink{};
    if (!MeasureInkBox(hdc, ch, fontH, bgColor, &ink)) {
        RECT rc{ 0, 0, w, h };
        DrawTextW(hdc, &ch, 1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return;
    }
    // 奇偶差 1 像素时向下取整：字形略偏上 / 偏左，半像素。
    const int x = (w - (ink.right - ink.left)) / 2 - ink.left;
    const int y = (h - (ink.bottom - ink.top)) / 2 - ink.top;
    SetTextAlign(hdc, TA_LEFT | TA_BASELINE);
    ExtTextOutW(hdc, x, y, 0, nullptr, &ch, 1, nullptr);
}

} // namespace

TipWindow::~TipWindow() {
    Destroy();
}

bool TipWindow::Create(HINSTANCE hInstance) {
    if (m_hwnd)
        return true;
    m_hInstance = hInstance;

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &TipWindow::WndProc;
    wc.hInstance     = hInstance;
    wc.lpszClassName = kClassName;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return false;

    // LAYERED enables per-pixel alpha via UpdateLayeredWindow; TOOLWINDOW
    // keeps us out of Alt-Tab and NOACTIVATE/TRANSPARENT make the tip
    // purely visual.
    m_hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT |
            WS_EX_LAYERED,
        kClassName, L"MushIMTip",
        WS_POPUP,
        0, 0, kTipWidth, kTipHeight,
        nullptr, nullptr, hInstance, this);
    if (!m_hwnd)
        return false;

    m_dpi = GetDpiForWindow(m_hwnd);
    m_fontH = Scale(13);
    RecreateFont();

    const int w = Scale(kTipWidth);
    const int h = Scale(kTipHeight);
    if (!EnsureBuffers(w, h))
        return false;
    Render();

    SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, w, h,
                 SWP_NOMOVE | SWP_NOACTIVATE | SWP_HIDEWINDOW);
    return true;
}

void TipWindow::Destroy() {
    if (m_hwnd) {
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
    if (m_dib) {
        DeleteObject(m_dib);
        m_dib = nullptr;
        m_bits = nullptr;
    }
    if (m_memDC) {
        DeleteDC(m_memDC);
        m_memDC = nullptr;
    }
    if (m_font) {
        DeleteObject(m_font);
        m_font = nullptr;
    }
    m_bufW = m_bufH = 0;
}

void TipWindow::RecreateFont() {
    if (m_font)
        DeleteObject(m_font);
    m_font = CreateTipFont(m_fontH > 0 ? m_fontH : Scale(13));
}

void TipWindow::ApplyConfig(const Config& config) {
    m_colorChinese    = config.colorChinese;
    m_colorEnglish    = config.colorEnglish;
    m_alpha           = config.alpha < 20 ? 20 : (config.alpha > 255 ? 255 : config.alpha);
    m_scalePct        = config.scalePct < 50 ? 50 : (config.scalePct > 200 ? 200 : config.scalePct);
    m_maxHeightPx     = config.maxHeightPx < 12 ? 12 : (config.maxHeightPx > 64 ? 64 : config.maxHeightPx);
    m_sizeFollowCaret = config.sizeFollowCaret;
    m_textBorderFollowAlpha = config.textBorderFollowAlpha;
    m_rendered = false; // 下一次 ShowState 时重绘
}

bool TipWindow::EnsureBuffers(int w, int h) {
    if (m_memDC && m_bufW == w && m_bufH == h)
        return true;

    if (!m_memDC) {
        HDC screen = GetDC(nullptr);
        m_memDC = CreateCompatibleDC(screen);
        ReleaseDC(nullptr, screen);
        if (!m_memDC)
            return false;
    }

    if (m_dib) {
        SelectObject(m_memDC, m_dibOld);
        DeleteObject(m_dib);
        m_dib = nullptr;
        m_bits = nullptr;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize        = sizeof(bmi.bmiHeader);
    bmi.bmiHeader.biWidth       = w;
    bmi.bmiHeader.biHeight      = -h; // top-down rows
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screen = GetDC(nullptr);
    m_dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &m_bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!m_dib)
        return false;

    m_dibOld = static_cast<HBITMAP>(SelectObject(m_memDC, m_dib));
    m_bufW = w;
    m_bufH = h;
    m_rendered = false;
    return true;
}

void TipWindow::Render() {
    if (!m_memDC || !m_bits || m_bufW <= 0 || m_bufH <= 0)
        return;

    // Start fully transparent; GDI only touches pixels inside the shapes it
    // draws, so anything left at RGB(0,0,0) afterwards is "outside".
    ZeroMemory(m_bits, static_cast<size_t>(m_bufW) * m_bufH * 4);

    const bool chinese = (m_state == ImeState::Chinese);
    const COLORREF bgColor = chinese ? m_colorChinese : m_colorEnglish;

    // 字体高度随提示高度走（设计比例 22:13），变化时重建。
    const int fontH = m_bufH * 13 / 22;
    if (fontH > 0 && m_fontH != fontH) {
        m_fontH = fontH;
        RecreateFont();
    }

    RECT rc{ 0, 0, m_bufW, m_bufH };
    HBRUSH brush = CreateSolidBrush(bgColor);
    HPEN   pen   = CreatePen(PS_SOLID, 1, RGB(0xFF, 0xFF, 0xFF));
    HGDIOBJ oldBrush = SelectObject(m_memDC, brush);
    HGDIOBJ oldPen   = SelectObject(m_memDC, pen);
    RoundRect(m_memDC, rc.left, rc.top, rc.right - 1, rc.bottom - 1,
              Scale(6), Scale(6));

    // 大写锁定时两种状态都显示 “A”；否则中文显示 “中”，英文显示 “英”。
    const wchar_t ch = m_capsLock ? L'A' : (chinese ? L'中' : L'英');
    SetBkMode(m_memDC, TRANSPARENT);
    SetTextColor(m_memDC, RGB(0xFF, 0xFF, 0xFF));
    HGDIOBJ oldFont = m_font ? SelectObject(m_memDC, m_font) : nullptr;
    DrawGlyphCentered(m_memDC, ch, m_bufW, m_bufH, m_fontH, bgColor);

    if (oldFont) SelectObject(m_memDC, oldFont);
    SelectObject(m_memDC, oldPen);
    SelectObject(m_memDC, oldBrush);
    DeleteObject(pen);
    DeleteObject(brush);

    // GDI 不写 alpha；背景始终半透明，文字和边框按勾选项决定是否跟随。
    const BYTE alpha = static_cast<BYTE>(m_alpha);
    const BYTE bgR = GetRValue(bgColor), bgG = GetGValue(bgColor), bgB = GetBValue(bgColor);
    auto* px = static_cast<BYTE*>(m_bits);
    const size_t count = static_cast<size_t>(m_bufW) * m_bufH;
    for (size_t i = 0; i < count; ++i, px += 4) {
        const BYTE b = px[0], g = px[1], r = px[2];
        if (r == 0 && g == 0 && b == 0) {
            px[3] = 0; // 圆角形状外保持完全透明
        } else {
            const bool background = r == bgR && g == bgG && b == bgB;
            const BYTE pixelAlpha = m_textBorderFollowAlpha || background ? alpha : 255;
            px[0] = static_cast<BYTE>((b * pixelAlpha) / 255);
            px[1] = static_cast<BYTE>((g * pixelAlpha) / 255);
            px[2] = static_cast<BYTE>((r * pixelAlpha) / 255);
            px[3] = pixelAlpha;
        }
    }

    POINT src{ 0, 0 };
    SIZE  size{ m_bufW, m_bufH };
    BLENDFUNCTION blend{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    HDC screen = GetDC(nullptr);
    UpdateLayeredWindow(m_hwnd, screen, nullptr, &size, m_memDC, &src,
                        0, &blend, ULW_ALPHA);
    ReleaseDC(nullptr, screen);

    m_rendered = true;
}

void TipWindow::ShowState(ImeState state, bool capsLock, const CaretPos& caret) {
    if (!m_hwnd)
        return;

    // 高度：跟随光标高度（上下留白、限幅）或用设计尺寸，再乘用户缩放。
    int hBase;
    if (m_sizeFollowCaret && caret.height > 0) {
        hBase = caret.height + Scale(6);
        if (hBase < Scale(16)) hBase = Scale(16);
        const int hMax = Scale(m_maxHeightPx);
        if (hBase > hMax) hBase = hMax;
    } else {
        hBase = Scale(kTipHeight);
    }
    const int h = hBase * m_scalePct / 100;
    const int w = h * kTipWidth / kTipHeight;

    int x = caret.anchor.x + Scale(kTipOffsetX);
    int y = caret.anchor.y + Scale(kTipOffsetY);

    // Keep the tip inside the work area of the monitor holding the caret.
    HMONITOR monitor = MonitorFromPoint(caret.anchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (GetMonitorInfoW(monitor, &mi)) {
        const RECT& wa = mi.rcWork;
        if (x + w > wa.right)
            x = caret.anchor.x - w - Scale(kTipOffsetX); // flip to the left of the caret
        if (y + h > wa.bottom)
            y = caret.anchor.y - h - caret.height - Scale(kTipOffsetY); // flip above
        if (x < wa.left)  x = wa.left;
        if (y < wa.top)   y = wa.top;
    }

    const bool stateChanged = !m_rendered || m_state != state || m_capsLock != capsLock;
    m_state = state;
    m_capsLock = capsLock;
    if (EnsureBuffers(w, h) && stateChanged)
        Render();

    // 位置与尺寸都没变且已在显示时，跳过 SetWindowPos：重复调用会反复
    // 触发置顶窗口的 Z 序运算，拖动其他窗口时造成全局卡顿。
    const bool positionChanged =
        x != m_lastX || y != m_lastY || w != m_lastW || h != m_lastH;
    if (!m_visible || positionChanged) {
        SetWindowPos(m_hwnd, HWND_TOPMOST, x, y, w, h,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        m_lastX = x;
        m_lastY = y;
        m_lastW = w;
        m_lastH = h;
        m_visible = true;
    }
}

void TipWindow::Hide() {
    if (m_hwnd && m_visible) {
        ShowWindow(m_hwnd, SW_HIDE);
        m_visible = false;
    }
}

LRESULT CALLBACK TipWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    TipWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<TipWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->m_hwnd = hwnd;
    } else {
        self = reinterpret_cast<TipWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self)
        return self->HandleMessage(msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT TipWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_DPICHANGED: {
        m_dpi = LOWORD(wParam);
        RecreateFont();
        m_rendered = false; // force a re-render at the new scale
        // Apply the system-suggested rect; the polling loop will re-anchor.
        auto* suggested = reinterpret_cast<RECT*>(lParam);
        SetWindowPos(m_hwnd, nullptr,
                     suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        // 让下一次 ShowState 无条件重新定位（缓存的位置已失效）。
        m_lastX = INT_MIN;
        m_lastY = INT_MIN;
        m_lastW = INT_MIN;
        m_lastH = INT_MIN;
        return 0;
    }
    }
    return DefWindowProcW(m_hwnd, msg, wParam, lParam);
}

} // namespace mushimtip
