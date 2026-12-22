#include "model.h"
#include <algorithm>
#include <dwmapi.h>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "dwmapi.lib")

namespace {
bool personalSetting(const wchar_t* name, bool fallback) {
    constexpr auto key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";
    DWORD value = 0, size = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD,
                        nullptr, &value, &size) == ERROR_SUCCESS ? value != 0 : fallback;
}

bool systemFlag(UINT action) {
    BOOL value = FALSE;
    return SystemParametersInfoW(action, 0, &value, 0) && value;
}

int brightness(COLORREF color) {
    return 299 * GetRValue(color) + 587 * GetGValue(color) + 114 * GetBValue(color);
}

template<class T>
HRESULT attribute(HWND window, DWMWINDOWATTRIBUTE key, T value) {
    return DwmSetWindowAttribute(window, key, &value, sizeof(value));
}
} // namespace

Material applyMaterial(HWND window, int theme) {
    Material m;
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    m.highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) &&
                     (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
    m.dark = m.highContrast
        ? brightness(GetSysColor(COLOR_WINDOW)) < brightness(GetSysColor(COLOR_WINDOWTEXT))
        : theme == 2 || (theme != 1 && !personalSetting(L"AppsUseLightTheme", true));
    m.animate = !m.highContrast && systemFlag(SPI_GETCLIENTAREAANIMATION);
    m.solid = m.highContrast || systemFlag(SPI_GETDISABLEOVERLAPPEDCONTENT) ||
              !personalSetting(L"EnableTransparency", false);
    if (!window) return m; // No HWND mutations in the offscreen renderer.

    attribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, BOOL(m.dark));
    attribute(window, DWMWA_WINDOW_CORNER_PREFERENCE, DWMWCP_ROUND);
    attribute(window, DWMWA_BORDER_COLOR, COLORREF(m.highContrast ? DWMWA_COLOR_DEFAULT : DWMWA_COLOR_NONE));

    // Probe the actual HWND. Desktop Acrylic requires Windows 11 build 22621.
    // Unsupported windows must never present premultiplied RGB over black.
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
    const MARGINS full{-1, -1, -1, -1};
    if (!m.solid && !(style & (WS_EX_LAYERED | WS_EX_NOREDIRECTIONBITMAP)) &&
        SUCCEEDED(attribute(window, DWMWA_SYSTEMBACKDROP_TYPE, DWMSBT_TRANSIENTWINDOW)) &&
        SUCCEEDED(DwmExtendFrameIntoClientArea(window, &full))) {
        // Build 26100+ has an explicit PARGB flag for GDI. Earlier releases
        // use the extended frame and reject the newer flag with E_INVALIDARG.
        const HRESULT alpha = attribute(window, DWMWA_REDIRECTIONBITMAP_ALPHA, BOOL(TRUE));
        m.acrylic = SUCCEEDED(alpha) || alpha == E_INVALIDARG;
    }
    if (!m.acrylic) {
        // Also undo any previous glass when a running user's settings change.
        const MARGINS zero{};
        attribute(window, DWMWA_REDIRECTIONBITMAP_ALPHA, BOOL(FALSE));
        attribute(window, DWMWA_SYSTEMBACKDROP_TYPE, DWMSBT_NONE);
        DwmExtendFrameIntoClientArea(window, &zero);
        m.solid = true;
    }
    return m;
}

unsigned char tintAlpha(const Material& m, int transparency) {
    if (m.solid || m.highContrast) return 255;
    const int t = std::clamp(transparency, 0, 50);
    if (!m.acrylic) return static_cast<unsigned char>(((100 - t) * 255 + 50) / 100);

    // Acrylic already includes a diffuse, tinted base. Ease the overlay down
    // to reveal the material, preserving a contrast floor for foreground text.
    const int floor = m.dark ? 71 : 38;
    const int x = 50 - t;
    return static_cast<unsigned char>(floor + ((255 - floor) * x * x * x + 62500) / 125000);
}
