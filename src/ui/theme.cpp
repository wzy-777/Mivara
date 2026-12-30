/**
 * THEME.CPP - light / dark / follow-system palette resolution for the GUI.
 *
 * 两套配色共用一个实时 Theme 实例，跟随系统时由平台接口决定当前配色。
 *
 * Polling policy: only Windows exposes a cheap "the user flipped the OS theme"
 * signal (one registry DWORD), so only Windows is polled from themeTick(). On
 * macOS/Linux the preference is read once — via `defaults`/`gsettings` — and
 * changing the OS theme takes effect on the next launch rather than spawning a
 * helper process every frame.
 */
#include "theme.h"

#include <cstdio>
#include <cstring>
#include <string>

/* ── palettes ─────────────────────────────────────────────────────────────
 * 按 WCAG 2.1 相对亮度计算，两个主题的白字与主按钮背景对比度均高于 5:1；
 * 次要文字在面板、按下背景和主色浅底上均高于 4.5:1。
 */
static SDL_Color rgb(unsigned hex)
{
    return SDL_Color{(Uint8)(hex >> 16), (Uint8)(hex >> 8), (Uint8)hex, 255};
}

static SDL_Color rgba(unsigned hex, Uint8 a)
{
    SDL_Color c = rgb(hex);
    c.a = a;
    return c;
}

static Theme lightPalette()
{
    Theme t;
    t.bg         = rgb(0xF4F7FB);
    t.surface    = rgb(0xFFFFFF);
    t.surfaceAlt = rgb(0xEDF2F8);
    t.hover      = rgb(0xE6EEF9);
    t.press      = rgb(0xDAE6F7);
    t.primary    = rgb(0x235EDC);
    t.primaryHover = rgb(0x194EC5);
    t.onPrimary  = rgb(0xFFFFFF);
    t.accent     = rgb(0x194FBF);
    t.accentSoft = rgba(0x3479EE, 0x25);
    t.success    = rgb(0x087253);
    t.successSoft = rgba(0x087253, 0x22);
    t.danger     = rgb(0xB5243E);
    t.dangerSoft = rgba(0xB5243E, 0x20);
    t.warning    = rgb(0x904E07);
    t.text       = rgb(0x182740);
    t.textDim    = rgb(0x50617A);
    t.inputBg    = rgb(0xF6F9FC);
    t.border     = rgb(0x78879C);
    t.line       = rgb(0xDDE5F0);
    t.shadow     = rgba(0x223E71, 0x0D);
    t.primaryTint = rgb(0xE5EFFF);  t.onPrimaryTint = t.accent;
    t.successTint = rgb(0xDDF6EE);  t.onSuccessTint = t.success;
    t.dangerTint  = rgb(0xFFE9EC);  t.onDangerTint  = t.danger;
    t.warningTint = rgb(0xFFF2DA);  t.onWarningTint = t.warning;
    t.landscape = {rgb(0x72B8FF), rgb(0xFFE7CD), rgb(0xFFF8DE), rgb(0x8FAEF0),
                   rgb(0x4775D9), rgb(0x2048A2), rgb(0x233D6A), rgb(0x91ADDB)};
    t.radius = 9;
    t.radiusCard = 16;
    return t;
}

static Theme darkPalette()
{
    Theme t;
    t.bg         = rgb(0x0D1420);
    t.surface    = rgb(0x161F2E);
    t.surfaceAlt = rgb(0x202C3F);
    t.hover      = rgb(0x26354B);
    t.press      = rgb(0x30415A);
    t.primary    = rgb(0x2E65DE);
    t.primaryHover = rgb(0x2458C9);
    t.onPrimary  = rgb(0xFFFFFF);
    t.accent     = rgb(0x9BC2FF);
    t.accentSoft = rgba(0x7FAEFF, 0x38);
    t.success    = rgb(0x60DEBA);
    t.successSoft = rgba(0x60DEBA, 0x25);
    t.danger     = rgb(0xFF8D9C);
    t.dangerSoft = rgba(0xFF8D9C, 0x25);
    t.warning    = rgb(0xFFC174);
    t.text       = rgb(0xEFF5FF);
    t.textDim    = rgb(0xADBDD3);
    t.inputBg    = rgb(0x111A29);
    t.border     = rgb(0x72849F);
    t.line       = rgb(0x2A394F);
    t.shadow     = rgba(0x000000, 0x24);
    t.primaryTint = rgb(0x1B3154);  t.onPrimaryTint = t.accent;
    t.successTint = rgb(0x113831);  t.onSuccessTint = t.success;
    t.dangerTint  = rgb(0x42232F);  t.onDangerTint  = t.danger;
    t.warningTint = rgb(0x402E1A);  t.onWarningTint = t.warning;
    t.landscape = {rgb(0x233979), rgb(0xBB99E8), rgb(0xFFF4DC), rgb(0x6566C9),
                   rgb(0x364CA6), rgb(0x142A68), rgb(0x94B8F6), rgb(0x5071AD)};
    t.radius = 9;
    t.radiusCard = 16;
    return t;
}

/* ── state ──────────────────────────────────────────────────────────────── */
static Theme      s_theme;
static ThemeMode  s_mode      = ThemeMode::System;
static bool       s_sys_dark  = false;
static bool       s_resolved  = false;
static Uint32     s_last_poll = 0;

/* ── OS preference ──────────────────────────────────────────────────────── */
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>

bool themeSystemDark()
{
    /* AppsUseLightTheme: 0 = dark apps, 1 = light apps. A missing key/value
     * means "never customised" → light, which is also the safe fallback. */
    HKEY k = nullptr;
    if (RegOpenKeyExA(HKEY_CURRENT_USER,
                      "Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &k) != ERROR_SUCCESS)
        return false;
    DWORD val = 1, sz = sizeof(val), type = 0;
    bool dark = false;
    if (RegQueryValueExA(k, "AppsUseLightTheme", nullptr, &type,
                         reinterpret_cast<LPBYTE>(&val), &sz) == ERROR_SUCCESS &&
        type == REG_DWORD)
        dark = (val == 0);
    RegCloseKey(k);
    return dark;
}

void themeTick(Uint32 now_ms)
{
    if (s_mode != ThemeMode::System) return;
    /* The registry read is cheap but not free — 2 s is far below the time it
     * takes a human to flip the setting and notice. */
    if (s_last_poll != 0 && (Uint32)(now_ms - s_last_poll) < 2000) return;
    s_last_poll = now_ms;
    const bool dark = themeSystemDark();
    if (dark == s_sys_dark && s_resolved) return;
    s_sys_dark = dark;
    s_resolved = true;
    s_theme = dark ? darkPalette() : lightPalette();
}

#else /* ── macOS / Linux ─────────────────────────────────────────────────── */

/* One-shot shell query. Failure is not an error: an unreadable preference just
 * means we stay on light. */
static bool queryCmd(const char *cmd, const char *needle)
{
    FILE *p = popen(cmd, "r");
    if (!p) return false;
    char buf[256] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, p);
    pclose(p);
    buf[n] = 0;
    return n > 0 && std::strstr(buf, needle) != nullptr;
}

bool themeSystemDark()
{
    /* fork+exec on the GUI thread: resolve() calls this from themeSetMode(),
     * which main() runs before the window exists and the appearance switcher
     * runs on every click. A slow or D-Bus-blocked gsettings would freeze the
     * UI, so the sample is taken exactly once per process — which is also what
     * theme.h documents for these platforms. */
    static int cached = -1;             /* -1 unknown, 0 light, 1 dark */
    if (cached < 0) {
#  ifdef __APPLE__
        cached = queryCmd("defaults read -g AppleInterfaceStyle 2>/dev/null", "Dark") ? 1 : 0;
#  else
        /* GNOME/GTK; other desktops simply report light. */
        cached = queryCmd("gsettings get org.gnome.desktop.interface color-scheme 2>/dev/null",
                          "dark") ? 1 : 0;
#  endif
    }
    return cached == 1;
}

void themeTick(Uint32 now_ms)
{
    /* No cheap change signal outside Windows: themeSystemDark() samples once
     * per process, so there is nothing to poll. */
    (void)now_ms;
}

#endif

/* ── public API ─────────────────────────────────────────────────────────── */
static void resolve()
{
    /* Always re-sample in System mode so the value themeTick() compares
     * against is the current one, and so a stale sample can never be reused
     * after the user switches back to System. */
    if (s_mode == ThemeMode::System) s_sys_dark = themeSystemDark();
    const bool dark = (s_mode == ThemeMode::Dark) ||
                      (s_mode == ThemeMode::System && s_sys_dark);
    s_theme = dark ? darkPalette() : lightPalette();
    s_resolved = true;
}

Theme &theme()
{
    if (!s_resolved) resolve();
    return s_theme;
}

ThemeMode themeMode()
{
    return s_mode;
}

void themeSetMode(ThemeMode mode)
{
    s_mode = mode;
    resolve();
}

const char *themeModeKey(ThemeMode mode)
{
    switch (mode) {
    case ThemeMode::Light: return "light";
    case ThemeMode::Dark:  return "dark";
    case ThemeMode::System:
    default:               return "system";
    }
}

bool themeModeFromKey(const char *key, ThemeMode &out)
{
    if (!key) return false;
    if (std::strcmp(key, "light") == 0)  { out = ThemeMode::Light;  return true; }
    if (std::strcmp(key, "dark") == 0)   { out = ThemeMode::Dark;   return true; }
    if (std::strcmp(key, "system") == 0) { out = ThemeMode::System; return true; }
    return false;
}
