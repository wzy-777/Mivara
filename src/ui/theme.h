/**
 * THEME.H - Mivara GUI colour system (light / dark / follow-system)
 *
 * The GUI is a hand-rolled SDL2 immediate-mode renderer, so there is no CSS:
 * every widget reads its colours from the single Theme instance returned by
 * theme(). Nothing in app.cpp may hardcode a colour.
 *
 * 亮色和暗色共用同一套层级。区分面板分隔线和输入框边界，也区分
 * 蓝底按钮与用作文字的强调色，避免暗色下蓝字对比度不足。
 *
 * "Follow system" reads the OS light/dark preference. Only Windows offers a
 * cheap change signal (a registry DWORD), so that is the only platform polled
 * at runtime; macOS/Linux resolve once at startup and never block the UI if
 * detection fails (failure ⇒ light).
 */
#ifndef MIVARA_THEME_H
#define MIVARA_THEME_H

#include <SDL2/SDL.h>

/* 插画按从远到近的顺序叠放山脊，日景和夜景共用构图。 */
struct Landscape {
    SDL_Color sky, haze, sun, ridge, hills, foreground, frame, stand;
};
struct Theme
{
    /* surfaces */
    SDL_Color bg;          /* page background                          */
    SDL_Color surface;     /* card / panel                             */
    SDL_Color surfaceAlt;  /* inset fill: segments, value boxes, chips  */
    SDL_Color hover;       /* pointer-over fill for neutral surfaces   */
    SDL_Color press;       /* neutral (secondary) button fill          */
    /* accents */
    SDL_Color primary;     /* filled primary button                    */
    SDL_Color primaryHover;
    SDL_Color onPrimary;   /* content drawn on a primary fill          */
    SDL_Color accent;      /* the blue used as foreground (active nav) */
    SDL_Color accentSoft;  /* translucent accent wash (radar rings)    */
    SDL_Color success;     /* green as foreground (status text)        */
    SDL_Color successSoft; /* translucent green wash                   */
    SDL_Color danger;      /* red as foreground (links, error text)    */
    SDL_Color dangerSoft;  /* translucent red wash                     */
    SDL_Color warning;     /* amber as foreground                      */
    /* text */
    SDL_Color text;
    SDL_Color textDim;
    SDL_Color inputBg;
    SDL_Color border;      /* sole edge of controls sitting on bg      */
    SDL_Color line;        /* 面板、按钮和列表的浅分隔线 */
    SDL_Color shadow;
    Landscape landscape;
    /* Opaque tint pairs: a chip's fill and the text that sits on it. The
     * translucent *Soft tokens above blend into whatever is behind them and so
     * cannot be contrast-checked; these are pre-composited against the surface
     * and are the ones to use when text is drawn on the tint. */
    SDL_Color primaryTint, onPrimaryTint;
    SDL_Color successTint, onSuccessTint;
    SDL_Color dangerTint,  onDangerTint;
    SDL_Color warningTint, onWarningTint;
    int radius;            /* control radius (buttons, inputs, chips)   */
    int radiusCard;        /* card / panel radius — larger than a control's */
};

/* Mode-independent constants. These are deliberately not palette tokens: a
 * destructive button is the same red in both modes, and it is dark enough for
 * white text (5.54:1) without a second pair of colours to keep in sync. */
#define DANGER_SOLID ((SDL_Color){0xC6, 0x2A, 0x3A, 0xFF})  /* white on it 5.54:1 */
#define SWITCH_ON    ((SDL_Color){0x15, 0x80, 0x3D, 0xFF})  /* white knob   5.01:1 */

enum class ThemeMode { Light, Dark, System };

/** The live palette. app.cpp aliases this as THEME. */
Theme &theme();

/** Configured mode (what the user picked, not what is currently painted). */
ThemeMode themeMode();
/** Switch mode; re-resolves the palette immediately. */
void themeSetMode(ThemeMode mode);
/** Re-resolve "follow system"; cheap, call once per frame. Rate-limits itself.
 *  Polls only on Windows — see the note above about the other platforms. */
void themeTick(Uint32 now_ms);
/** Raw OS preference (true = dark). Exposed for logging/diagnostics. */
bool themeSystemDark();

/** "light" | "dark" | "system" — the config.ini spelling. */
const char *themeModeKey(ThemeMode mode);
/** Parse a config.ini value; returns false and leaves 'out' untouched if unknown. */
bool themeModeFromKey(const char *key, ThemeMode &out);

#endif
