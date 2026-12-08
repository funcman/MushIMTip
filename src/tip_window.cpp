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
    return CreateFontW(-pixelHeight, 0, 0, 0, FW_SEMIBOLD,
                       FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                       L"Microsoft YaHei UI");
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

    const wchar_t* text = chinese ? L"中" : L"英";
    SetBkMode(m_memDC, TRANSPARENT);
    SetTextColor(m_memDC, RGB(0xFF, 0xFF, 0xFF));
    HGDIOBJ oldFont = m_font ? SelectObject(m_memDC, m_font) : nullptr;
    DrawTextW(m_memDC, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    if (oldFont) SelectObject(m_memDC, oldFont);
    SelectObject(m_memDC, oldPen);
    SelectObject(m_memDC, oldBrush);
    DeleteObject(pen);
    DeleteObject(brush);

    // Alpha pass (GDI leaves the alpha byte at 0). UpdateLayeredWindow wants
    // premultiplied colors, so background pixels get bg*alpha/255.
    const BYTE bgAlpha = static_cast<BYTE>(m_alpha);
    auto* px = static_cast<BYTE*>(m_bits);
    const BYTE bgR = GetRValue(bgColor);
    const BYTE bgG = GetGValue(bgColor);
    const BYTE bgB = GetBValue(bgColor);
    const size_t count = static_cast<size_t>(m_bufW) * m_bufH;
    for (size_t i = 0; i < count; ++i, px += 4) {
        const BYTE b = px[0], g = px[1], r = px[2];
        if (r == 0 && g == 0 && b == 0) {
            px[3] = 0; // outside the rounded shape
        } else if (r == bgR && g == bgG && b == bgB) {
            px[0] = static_cast<BYTE>((b * bgAlpha) / 255);
            px[1] = static_cast<BYTE>((g * bgAlpha) / 255);
            px[2] = static_cast<BYTE>((r * bgAlpha) / 255);
            px[3] = bgAlpha;
        } else {
            px[3] = 255; // text, border, and their antialiased edges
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

void TipWindow::ShowState(ImeState state, const CaretPos& caret) {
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

    const bool stateChanged = !m_rendered || m_state != state;
    m_state = state;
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
