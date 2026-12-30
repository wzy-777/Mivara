/**
 * APP.CPP – Mivara GUI LAUNCHER (SDL2 + SDL2_ttf)
 *
 * 顶栏保留品牌和窗口操作，左侧栏切换主页和设置。
 * 搜索、发送、接收和历史记录从主页进入。
 *
 * Screens:
 *   HOME       – connect entry / receive bar / history; a running sender
 *                session (mirror / extend / stitch) or a failed attempt also
 *                lives here with its status, details and controls
 *                接收状态与服务信息在主页原位展开，不再单独切页。
 *   SEARCHING  – "搜索中" (SSDP discovery on a background thread)
 *   FOUND      – 投屏 / 扩展 / 拼接 / 文件
 *   NOT_FOUND  – 继续搜索 / 手动输入 IP / 返回主页
 *   MANUAL_IP  – type a receiver IP, then the same mode choice
 *   SETTINGS   – AppConfig editor (codec / hw / quality / fps / bitrate / …)
 *
 * Children run either with their own console (show_status_console=1) or
 * hidden with stdout+stderr captured into a log ring that feeds a second
 * "Mivara 日志" window; STAT| lines feed the home session card.
 *
 * Stopping the sender is always graceful (Ctrl+C / SIGINT) so vddShutdown()
 * detaches the virtual display – never TerminateProcess as the first resort.
 */
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "auth.h"
#include "config.h"
#include "discover.h"
#include "history.h"
#include "filexfer.h"
#include "kvm.h"
#include "logo_icon.h"
#include "theme.h"
#include "tray.h"
#include "update.h"
#include "vdd.h"
#include "version.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <shellapi.h>      /* ShellExecuteW — hand files to explorer.exe */
#  include <SDL2/SDL_syswm.h>  /* HWND for the tray-restore foreground force */
#else
#  include <unistd.h>
#  include <fcntl.h>
#  include <dirent.h>
#  include <sys/types.h>
#  include <sys/stat.h>
#  include <sys/wait.h>
#  include <signal.h>
#  include <limits.h>
#endif

/* ── metrics ───────────────────────────────────────────────────────────────
 * 主窗口在原有内容区左侧增加导航，不压缩设备行或双栏文件页。
 * 分离的文件窗口没有导航，仍用原来的内容区宽度。
 */
#define NAV_W 112
#define CONTENT_W 880
#define WIN_W (NAV_W + CONTENT_W)
#define WIN_H 700
#define LOG_WIN_W 460
#define LOG_WIN_H 540
#define LOG_CAP 2000
#define HIST_VISIBLE 5

/* 页面相对内容区居中，模态框覆盖并居中于整个主窗口。 */
#define CONTENT_CX (NAV_W + CONTENT_W / 2)

/* Content padding. */
#define PAD 24

/* Spacing scale (4px base). */
#define SP1 4
#define SP2 8
#define SP3 12
#define SP4 16
#define SP5 20
#define SP6 24

/* Type scale. Bold faces degrade to the regular one when unavailable. */
#define FONT_DISPLAY 26                 /* 连接区和独立状态标题 */
#define FONT_TITLE   22                 /* 卡片与页面标题 */
#define FONT_BODY    16                 /* row labels, section headers         */
#define FONT_SMALL   14                 /* captions, buttons, chips            */

/* ── shared layout ─────────────────────────────────────────────────────────
 * buildButtons() (hit rects) and renderScreen() (painted rects) both read
 * these. They used to be written out twice as separate literals, which is how
 * the home status text ended up painted underneath the action cards and the
 * settings 编码 label ended up under the codec control. Anything positional
 * belongs here, never inline in either function.
 */
#define HEADER_H 60
#define NAV_ITEM_X 10
#define NAV_ITEM_W (NAV_W - 2 * NAV_ITEM_X)
#define NAV_ITEM_H 44
#define NAV_HOME_Y (HEADER_H + 20)
#define NAV_SET_Y (NAV_HOME_Y + NAV_ITEM_H + 8)

#define HDR_WORD_X (PAD + 42)

/* Header appearance switcher: three icon cells on a track, right-aligned with
 * the content column. The cells carry sun / moon / monitor glyphs, not text;
 * this is the only appearance control — Settings does not repeat it. */
#define SEG_Y ((HEADER_H - SEG_H) / 2)
#define SEG_H 32
#define SEG_PAD 3
#define SEG_CELL_W 34
#define SEG_CELL_GAP 2
#define SEG_CELL_H (SEG_H - SEG_PAD * 2)
#define SEG_W (SEG_PAD * 2 + SEG_CELL_W * 3 + SEG_CELL_GAP * 2)
#ifdef _WIN32
/* The Windows window is borderless (the native caption is a bright OS bar on
 * light themes), so minimize/close live in the app header, flush with its
 * right edge. The appearance switcher and update button shift left to make
 * room. */
#define HDR_BTN_W 40
#define HDR_BTN_H SEG_H
#define HDR_BTN_Y SEG_Y
#define HDR_CLOSE_X (WIN_W - 10 - HDR_BTN_W)
#define HDR_MIN_X (HDR_CLOSE_X - HDR_BTN_W)
#define SEG_X (HDR_MIN_X - 14 - SEG_W)
#else
#define SEG_X (BODY_R - SEG_W)          /* flush with the content's right edge  */
#endif
#define SEG_CELL_X(i) (SEG_X + SEG_PAD + (i) * (SEG_CELL_W + SEG_CELL_GAP))

/* Header update button: present only while a release is waiting, immediately to
 * the left of the appearance switcher and the same height, so the two read as
 * one row of header controls. It is a ghost hit area — drawHeader() paints it,
 * because its fill depends on the update state (see updateBadgeVisible). */
#define UPD_BTN_W 30
#define UPD_BTN_H SEG_H
#define UPD_BTN_X (SEG_X - 10 - UPD_BTN_W)
#define UPD_BTN_Y SEG_Y

#define BODY_X (NAV_W + PAD)
#define BODY_W (CONTENT_W - PAD * 2)
#define BODY_R (BODY_X + BODY_W)

#define CARD_R THEME.radiusCard

/* 更新通知只在出现时占位，提示文字与翻页信息共用底栏。 */
#define HOME_BAND_Y (HEADER_H + 16)
#define HOME_BAND_H 32
#define HOME_CARD_H 156
#define HOME_CONNECT_X (BODY_X + 28)
#define HOME_CONNECT_W 128
#define HOME_CONNECT_H 40
#define HOME_CONNECT_Y (homeCardY() + 86)
/* While any sender session is active (or a failed attempt awaits retry) the
 * hero card becomes the session card: status, target, details or the stitch
 * direction switch, 日志 / 停止, or 日志 / 关闭 / 重试 after a failure. It is
 * taller than the idle card and pushes the receive bar + history down; see
 * homeCardH()/homeHistVisible(). */
#define HOME_SESSION_CARD_H 168
#define HOME_SESSION_ACTION_H 36
#define HOME_SESSION_LOG_W 76
#define HOME_SESSION_STOP_W 108
#define HOME_SESSION_STOP_X (BODY_R - PAD - HOME_SESSION_STOP_W)
#define HOME_SESSION_LOG_X (HOME_SESSION_STOP_X - 8 - HOME_SESSION_LOG_W)
#define HOME_SESSION_ACTION_Y (homeCardY() + 20)
/* The failed state swaps 停止 for 重试 and adds a 关闭 that returns to the
 * connect card (the failure card must not strand the search entry). */
#define HOME_SESSION_RETRY_W 84
#define HOME_SESSION_CLOSE_W 64
#define HOME_SESSION_RETRY_X (BODY_R - PAD - HOME_SESSION_RETRY_W)
#define HOME_SESSION_CLOSE_X (HOME_SESSION_RETRY_X - 8 - HOME_SESSION_CLOSE_W)
#define HOME_SESSION_FAIL_LOG_X (HOME_SESSION_CLOSE_X - 8 - HOME_SESSION_LOG_W)

/* The receive bar and history card follow the home hero card (which grows for
 * a sender session); their Y positions are homeRecvBarY()/homeHistCardY(). */
#define RECV_BAR_H 68
#define RECV_DETAILS_H 110
#define RECV_BAR_ACT_W 96
#define RECV_BAR_ACT_H 34
#define RECV_BAR_ACT_X (BODY_R - PAD - RECV_BAR_ACT_W)
#define RECV_DETAIL_X (RECV_BAR_ACT_X - 88)
#define RECV_COPY_X (RECV_DETAIL_X - 76)
#define RECV_IP_X (RECV_COPY_X - 148)
#define RECV_INFO_Y (homeRecvBarY() + RECV_BAR_H)
#define RECV_LOG_X (BODY_R - PAD - 92)
#define RECV_SETTINGS_X (RECV_LOG_X - 114)

#define HOME_BOTTOM 660
#define PAGER_Y 678
#define PAGER_BTN_W 72
#define PAGER_PREV_X (BODY_R - PAGER_BTN_W * 2 - 8)
#define PAGER_NEXT_X (BODY_R - PAGER_BTN_W)
#define PAGER_H 30
#define HIST_HEADER_H 46
#define HIST_ROW_H 56
#define HIST_FOOT_H 4
#define HIST_ROW_X (BODY_X + 12)
#define HIST_ROW_W (BODY_W - 24)
#define HIST_NAME_X (HIST_ROW_X + 60)
#define HIST_DEL_X (BODY_R - 64)
#define MODE_BTN_W 80
#define MODE_BTN_GAP 8
#define MODE_BTN_H 34
#define MODE_GROUP_W (3 * MODE_BTN_W + 2 * MODE_BTN_GAP)
#define HIST_FILE_X (HIST_DEL_X - 12 - MODE_BTN_W)
#define HIST_BTN_X (HIST_FILE_X - MODE_BTN_GAP - MODE_GROUP_W)
#define HIST_TEXT_W (HIST_BTN_X - 12 - HIST_NAME_X)
#define MANUAL_BOX_W 416
#define MANUAL_BOX_X (CONTENT_CX - MANUAL_BOX_W / 2)
#define MANUAL_BOX_Y 296
#define MANUAL_BOX_H 56
#define MANUAL_PASTE_X (MANUAL_BOX_X + MANUAL_BOX_W - 78)

/* 文件传输: a dynamic layout computed from a canvas rect. Attached mode uses
 * the body column; the detached window uses its whole client area. Both
 * buildButtons() and the renderer read fileLayout(), so a control can never be
 * painted in one place and clicked in another. */
#define FILE_PANE_GAP 12
#define FILE_SPLIT_GAP 12
#define FILE_ROW_H 32
#define FILE_COL_H 22
#define FILE_VISIBLE 6          /* default visible rows */
#define FILE_VISIBLE_MIN 2
#define FILE_VISIBLE_MAX 12
#define FILE_TASK_ROW_H 30
#define FILE_TASK_VISIBLE_MAX 6
#define FILE_TOOL_BTN 26
#define FILE_TITLE_H 28
#define FILE_DEV_H 32
#define FILE_TASK_HDR_H 42
#define FILE_TASK_MIN_ROWS 2
/* Column resize floor (logical px); dates fall back to the short format. */
#define FILE_COL_PAD 8
#define FILE_COL_DATE_CHROME (FILE_COL_PAD + 2)
#define FILE_COL_MIN_NAME 72
/* Date text draws inside date_w - FILE_COL_DATE_CHROME.  84/126 drawable px
 * keeps "MM/DD HH:MM" / "YYYY/MM/DD HH:MM" unclipped at every quarter-step
 * display scale up to 300% (94/136 total column widths). */
#define FILE_COL_MIN_DATE_DRAW 84
#define FILE_COL_MIN_DATE (FILE_COL_MIN_DATE_DRAW + FILE_COL_DATE_CHROME)
#define FILE_COL_FULL_DATE_DRAW 126
#define FILE_COL_FULL_DATE (FILE_COL_FULL_DATE_DRAW + FILE_COL_DATE_CHROME)
#define FILE_COL_MIN_TYPE 42
#define FILE_COL_MIN_SIZE 60

/* Pane height offset from the default six-row layout; the splitter under the
 * two directory panes edits this and the file rows follow (clamped per mode). */
static int g_file_split_extra = 0;

struct FileLayout {
    SDL_Rect canvas, title, dev;
    SDL_Rect panes[2], toolBtn[2][5], pathBox[2], roots[2];
    SDL_Rect colHdr[2], rows[2][FILE_VISIBLE_MAX], checks[2][FILE_VISIBLE_MAX];
    SDL_Rect checkAll[2], send[2], foot[2];
    SDL_Rect detach, backMain;
    SDL_Rect split;          /* grab strip between the panes and the task card */
    SDL_Rect card, cardHdr, cardCols, cardFooter, qa[4];
    SDL_Rect taskRows[FILE_TASK_VISIBLE_MAX];
    SDL_Rect taskLoc[FILE_TASK_VISIBLE_MAX], taskRem[FILE_TASK_VISIBLE_MAX];
    int file_visible = FILE_VISIBLE;
    int task_visible = 0;
};

static SDL_Rect fileCanvas(bool detached)
{
    const int y = (detached ? 0 : HEADER_H) + 14;
    return SDL_Rect{detached ? PAD : BODY_X, y, BODY_W, WIN_H - y - 14};
}

/* Valid range for g_file_split_extra in one page geometry: file rows stay
 * between FILE_VISIBLE_MIN and MAX and the task card keeps room for two rows. */
static void fileSplitBounds(const SDL_Rect &c, int &lo, int &hi)
{
    const int toolbar_h = FILE_TOOL_BTN + 16;
    const int chrome_h = toolbar_h + FILE_COL_H + 24;
    const int base_h = chrome_h + FILE_VISIBLE * FILE_ROW_H;
    const int min_pane_h = chrome_h + FILE_VISIBLE_MIN * FILE_ROW_H;
    const int min_card_h = FILE_TASK_HDR_H + FILE_COL_H +
                           FILE_TASK_MIN_ROWS * FILE_TASK_ROW_H + 6 + 28;
    const int pane_top = c.y + FILE_TITLE_H + FILE_DEV_H + 12;
    const int total_h = c.y + c.h - pane_top;
    int max_pane_h = total_h - FILE_SPLIT_GAP - min_card_h;
    if (max_pane_h < min_pane_h) max_pane_h = min_pane_h;
    lo = min_pane_h - base_h;
    hi = max_pane_h - base_h;
}

static FileLayout fileLayout(const SDL_Rect &c)
{
    FileLayout L{};
    L.canvas = c;
    L.title = SDL_Rect{c.x, c.y, c.w, FILE_TITLE_H};
    L.dev = SDL_Rect{c.x, L.title.y + L.title.h + 6, c.w, FILE_DEV_H};
    const int pane_top = L.dev.y + L.dev.h + 6;
    const int pane_w = (c.w - FILE_PANE_GAP) / 2;
    const int toolbar_h = FILE_TOOL_BTN + 16;
    const int chrome_h = toolbar_h + FILE_COL_H + 24;
    const int base_pane_h = chrome_h + FILE_VISIBLE * FILE_ROW_H;
    int lo = 0, hi = 0;
    fileSplitBounds(c, lo, hi);
    int extra = std::clamp(g_file_split_extra, lo, hi);
    const int pane_h = base_pane_h + extra;
    L.file_visible = (pane_h - chrome_h) / FILE_ROW_H;
    L.file_visible = std::clamp(L.file_visible, FILE_VISIBLE_MIN,
                                FILE_VISIBLE_MAX);
    const int rows = L.file_visible;
    for (int side = 0; side < 2; ++side) {
        SDL_Rect &p = L.panes[side];
        p = SDL_Rect{c.x + side * (pane_w + FILE_PANE_GAP), pane_top,
                     pane_w, pane_h};
        const SDL_Rect tools{p.x + 8, p.y + 8, p.w - 16, FILE_TOOL_BTN};
        int bx = tools.x;
        for (int i = 0; i < 5; ++i) {
            L.toolBtn[side][i] = SDL_Rect{bx, tools.y, FILE_TOOL_BTN, tools.h};
            bx += FILE_TOOL_BTN + 4;
        }
        const int end = tools.x + tools.w - FILE_TOOL_BTN;
        L.pathBox[side] = SDL_Rect{bx, tools.y, end - bx - 4, tools.h};
        L.roots[side] = SDL_Rect{end, tools.y, FILE_TOOL_BTN, tools.h};
        const int header_y = p.y + toolbar_h;
        L.colHdr[side] = SDL_Rect{p.x + 4, header_y, p.w - 8, FILE_COL_H};
        L.checkAll[side] = SDL_Rect{p.x + 8, header_y + (FILE_COL_H - 16) / 2, 16, 16};
        for (int slot = 0; slot < rows; ++slot) {
            SDL_Rect &r = L.rows[side][slot];
            r = SDL_Rect{p.x + 4, header_y + FILE_COL_H + slot * FILE_ROW_H,
                         p.w - 8, FILE_ROW_H - 2};
            L.checks[side][slot] = SDL_Rect{r.x + 4, r.y + 8, 16, 16};
        }
        L.foot[side] = SDL_Rect{p.x + 8, p.y + pane_h - 24, p.w - 16, 18};
    }
    L.send[0] = SDL_Rect{L.panes[0].x + L.panes[0].w - 80, L.dev.y + 3, 80, 26};
    L.send[1] = SDL_Rect{L.panes[1].x, L.dev.y + 3, 80, 26};
    L.detach = SDL_Rect{c.x + c.w - 64, c.y + 1, 64, 26};
    L.backMain = SDL_Rect{c.x + c.w - 134, c.y + 1, 64, 26};
    L.split = SDL_Rect{c.x, pane_top + pane_h, c.w, FILE_SPLIT_GAP};
    L.card = SDL_Rect{c.x, pane_top + pane_h + FILE_SPLIT_GAP, c.w,
                      c.y + c.h - (pane_top + pane_h + FILE_SPLIT_GAP)};
    L.cardHdr = SDL_Rect{L.card.x, L.card.y, L.card.w, FILE_TASK_HDR_H};
    L.cardCols = SDL_Rect{L.card.x + 12, L.card.y + FILE_TASK_HDR_H,
                          L.card.w - 24, FILE_COL_H};
    L.cardFooter = SDL_Rect{L.card.x, L.card.y + L.card.h - 28, L.card.w, 28};
    int qx = L.card.x + L.card.w - 12;
    static const int qw[4] = {82, 82, 82, 106};
    for (int i = 3; i >= 0; --i) {
        qx -= qw[i];
        L.qa[i] = SDL_Rect{qx, L.card.y + 8, qw[i], 26};
        qx -= 6;
    }
    const int rows_top = L.card.y + FILE_TASK_HDR_H + FILE_COL_H;
    const int avail = L.cardFooter.y - rows_top - 6;
    L.task_visible = avail / FILE_TASK_ROW_H;
    if (L.task_visible > FILE_TASK_VISIBLE_MAX)
        L.task_visible = FILE_TASK_VISIBLE_MAX;
    if (L.task_visible < 2) L.task_visible = 2;
    for (int slot = 0; slot < L.task_visible; ++slot) {
        SDL_Rect &r = L.taskRows[slot];
        r = SDL_Rect{L.card.x + 12, rows_top + slot * FILE_TASK_ROW_H,
                     L.card.w - 24, FILE_TASK_ROW_H - 2};
        L.taskRem[slot] = SDL_Rect{r.x + r.w - 46, r.y + 4, 46, 22};
        L.taskLoc[slot] = SDL_Rect{r.x + r.w - 96, r.y + 4, 46, 22};
    }
    return L;
}

/* 发现结果与历史记录共用模式按钮，后者还需要留出删除入口。 */
#define TITLE_Y 78
#define SEARCH_BACK_W 118
#define SEARCH_BUTTON_H 38
#define FOUND_ROW_Y0 (TITLE_Y + SEARCH_BUTTON_H + 22)
#define FOUND_ROW_H 78
#define FOUND_VISIBLE 6
#define DEV_BTN_X (BODY_R - PAD - MODE_BTN_W - MODE_BTN_GAP - MODE_GROUP_W)

static bool homeSenderSession();
static bool homeSenderFailed();
static bool homeSessionCard();
static int  homeCardY();
static int  homeCardH();
static int  homeRecvBarY();
static int  homeRecvBarActY();
static int  homeHistCardY();
static int  homeHistVisible();

static SDL_Rect rcHistRow(int i)
{
    return SDL_Rect{HIST_ROW_X, homeHistCardY() + HIST_HEADER_H + i * HIST_ROW_H,
                    HIST_ROW_W, HIST_ROW_H};
}

static SDL_Rect rcFoundRow(int i)
{
    return SDL_Rect{HIST_ROW_X, FOUND_ROW_Y0 + i * FOUND_ROW_H,
                    HIST_ROW_W, FOUND_ROW_H};
}

/* In-session four-way 拼接 switch, inside the home session card under the
 * target line. */
#define ST_DIR_CAPTION_W 82
#define ST_DIR_CHIP_W 70
#define ST_DIR_CHIP_H 30
#define HOME_STITCH_DIR_Y (homeCardY() + 96)
#define HOME_STITCH_CHIP_X(i) \
    (BODY_X + PAD + ST_DIR_CAPTION_W + (i) * (ST_DIR_CHIP_W + 8))

/* 设置：左边固定分类，右边只替换当前分类的控件。 */
#define SET_CARD_Y 132
#define SET_TITLE_Y (TITLE_Y + SEARCH_BUTTON_H / 2)
#define SET_MENU_W 212
#define SET_MENU_H 72
#define SET_MENU_PAD 8
#define SET_MENU_GAP 16
#define SET_PANE_X (BODY_X + SET_MENU_W + SET_MENU_GAP)
#define SET_PANE_W (BODY_R - SET_PANE_X)
#define SET_PAD 24
#define SET_LIST_X (SET_PANE_X + SET_PAD)
#define SET_LIST_W (SET_PANE_W - 2 * SET_PAD)
#define SET_LIST_R (SET_LIST_X + SET_LIST_W)
#define SET_GROUP_H 176
#define SET_GROUP_Y(i) (SET_CARD_Y + (i) * (SET_GROUP_H + 16))
#define SET_PREF_Y(group, row) (SET_GROUP_Y(group) + 52 + (row) * 54)
#define SET_PREF_H 44
#define SET_CLIP_Y (SET_GROUP_Y(2) + 18)
#define SET_UPD_H 152
#define SET_UPD_BTN_Y (SET_CARD_Y + SET_UPD_H - 54)
#define SET_UPD_X(i) (SET_LIST_R - 126 - (2 - (i)) * 134)
#define SET_CHECK_Y (SET_CARD_Y + SET_UPD_H + 34)
#define SET_ACT_Y 640
#define SET_ACT_H 40

/* 接收与安全 */
#define SEC_SWITCH_H 114
#define SEC_AUTH_Y (SET_CARD_Y + SEC_SWITCH_H + 16)
#define SEC_AUTH_H 288
#define SEC_TOGGLE_Y (SET_CARD_Y + 50)
#define SEC_POLICY_Y(i) (SEC_AUTH_Y + 52 + (i) * 44)
#define SEC_POLICY_X (SET_LIST_X + 18)
#define SEC_PW_ROW_Y (SEC_AUTH_Y + 204)

/* Authorization modals: the receiver's approval request and the sender's
 * password prompt. Both are overlays drawn above the screen but below the
 * buttons, which buildButtons() limits to the dialog's own cells. */
#define AUTH_DLG_W 460
#define AUTH_DLG_H 250
#define AUTH_DLG_X ((WIN_W - AUTH_DLG_W) / 2)
#define AUTH_DLG_Y 220
#define CONFIRM_H 176
#define CONFIRM_Y ((WIN_H - CONFIRM_H) / 2)
#define CONFIRM_ACTION_Y (CONFIRM_Y + CONFIRM_H - 60)

#define PW_DLG_W 460
#define PW_DLG_H 286
#define PW_DLG_X ((WIN_W - PW_DLG_W) / 2)
#define PW_DLG_Y 200
#define PW_FIELD_X (PW_DLG_X + 24)
#define PW_FIELD_Y (PW_DLG_Y + 78)
#define PW_FIELD_W (PW_DLG_W - 48)
#define PW_FIELD_H 44
#define PW_SHOW_X (PW_FIELD_X + PW_FIELD_W - 116)
#define PW_SHOW_Y (PW_FIELD_Y + PW_FIELD_H + 12)

/* 设置 / 修改连接密码: one masked field. The 显示密码 link is the only
 * safeguard against a typo now that there is no confirmation field. */
#define SETPW_DLG_W 460
#define SETPW_DLG_H 250
#define SETPW_DLG_X ((WIN_W - SETPW_DLG_W) / 2)
#define SETPW_DLG_Y 190
#define SETPW_FIELD_X (SETPW_DLG_X + 24)
#define SETPW_FIELD_W (SETPW_DLG_W - 48)
#define SETPW_FIELD_H 38
#define SETPW_A_Y (SETPW_DLG_Y + 84)
#define SETPW_SHOW_X (SETPW_FIELD_X + SETPW_FIELD_W - 116)
#define SETPW_SHOW_Y (SETPW_A_Y + SETPW_FIELD_H + 10)

/* 编码和传输上下排列，所有步进器、选项组和开关右对齐。 */
#define SET_ENCODE_H 250
#define SET_GRID_Y0 (SET_CARD_Y + 52)
#define SET_CODEC_W 80
#define SET_CODEC_X(i) (SET_LIST_R - SET_CODEC_W - (3 - (i)) * (SET_CODEC_W + 8))
#define SET_ROW_Y(i) (SET_CARD_Y + 102 + (i) * 46)
#define SET_TRANSFER_Y (SET_CARD_Y + SET_ENCODE_H + 16)
#define SET_TRANSFER_H 210
#define SET_STREAM_Y(i) (SET_TRANSFER_Y + 48 + (i) * 46)
#define SET_TOGGLE_Y0 (SET_STREAM_Y(0) - 6)
#define SET_STEP_W 36
#define SET_VAL_W 118
#define SET_VALUE_X (SET_LIST_R - SET_STEP_W - 8 - SET_VAL_W)
#define SET_MINUS_X (SET_VALUE_X - SET_STEP_W - 8)
#define SET_PLUS_X  (SET_VALUE_X + SET_VAL_W + 8)
#define SET_HELP_W 26
#define SET_HELP_X (SET_LIST_R - SET_HELP_W)
#define SET_HELP_Y (SET_CARD_Y + 15)

/* ── theme ─────────────────────────────────────────────────────────────────
 * The palette lives in theme.cpp (light / dark / follow-system). THEME is an
 * alias for the live instance so call sites read the same as before, but it is
 * re-read every frame — never cache a Theme:: field across a frame boundary.
 */
#define THEME (theme())

/* ── screens ─────────────────────────────────────────────────────────────── */
enum Screen {
    SCR_HOME,
    SCR_SEARCHING,
    SCR_FOUND,
    SCR_NOT_FOUND,
    SCR_MANUAL_IP,
    SCR_SETTINGS,
    SCR_FILES,
};

/* 设置以外的页面都属于主页，包括会话、连接历史和文件传输。 */
enum NavTab { NAV_HOME, NAV_SETTINGS };

/* Send-side mode. The keys are exactly the sender's --mode values and the
 * strings stored in history.ini, so a row can be replayed without a table. */
enum SendMode { SEND_MIRROR = 0, SEND_EXTEND, SEND_STITCH };

static const char *sendModeKey(int mode)
{
    switch (mode) {
    case SEND_EXTEND: return "extend";
    case SEND_STITCH: return "stitch";
    default:          return "mirror";
    }
}
static int sendModeFromKey(const std::string &key)
{
    if (key == "extend") return SEND_EXTEND;
    if (key == "stitch") return SEND_STITCH;
    return SEND_MIRROR;
}
static const char *sendModeLabel(int mode)
{
    switch (mode) {
    case SEND_EXTEND: return "扩展";
    case SEND_STITCH: return "拼接";
    default:          return "投屏";
    }
}

/* Sender connection phase. The sender used to fold 连接中 / 等待密码 / 等待授权 /
 * 验证中 / 已授权未开流 into one "会话进行中" screen; the phase is now the only
 * source for that screen's copy, so waiting is never shown as an active
 * session. STAT|event=start (video) or event=stitch (拼接) is the only way into
 * SP_LIVE. */
enum SendPhase {
    SP_IDLE = 0,
    SP_CONNECTING,
    SP_PASSWORD,
    SP_WAIT_AUTH,
    SP_VERIFY,
    SP_GRANTED,
    SP_LIVE,
    SP_FAILED
};
static SendPhase g_send_phase = SP_IDLE;

/* A stitch controller that lost its socket stays alive and reconnects. The
 * home stitch card must remain visible (with its 停止拼接 button) and every
 * STAT line produced during the outage must not be mistaken for a fresh
 * session. */
static bool g_stitch_reconnecting = false;
static const char *const kStitchReconnectNote =
    "连接中断，正在自动重连";

/* The failed session card must keep its reason after g_status_note is cleared
 * (openSettings/cancelSettings/save) or overwritten by an unrelated action
 * (e.g. starting the receiver). Written by launchStream()/childExited(),
 * cleared by a new launch, stopSender() and 关闭. */
static std::string g_sender_fail_reason;

/* STAT lines are last-wins and can arrive out of order on a slow link: once the
 * session is live, an older auth line must not drag the UI back to 等待授权. */
static void setSendPhase(SendPhase p)
{
    if (g_send_phase == SP_LIVE &&
        (p == SP_CONNECTING || p == SP_PASSWORD || p == SP_WAIT_AUTH ||
         p == SP_VERIFY || p == SP_GRANTED))
        return;
    g_send_phase = p;
}

/* ── button ids ──────────────────────────────────────────────────────────── */
enum BtnId {
    BTN_NONE = -1,
    /* home */
    BTN_HOME_RECEIVE_STOP = 102,
    BTN_HOME_SENDER_STOP,
    BTN_HOME_CONNECT,                   /* 主页「搜索设备」 */
    BTN_HOME_RECV_START,                /* 接收状态栏 开启 / 重试   */
    BTN_HOME_RECV_DETAIL,               /* 在主页展开或收起接收详情 */
    BTN_HOME_RECV_SETTINGS,             /* 接收状态栏 → 接收与安全  */
    BTN_HOME_SESSION_LOG,               /* 拼接会话卡 · 日志        */
    BTN_HOME_SESSION_RETRY,             /* 拼接失败卡 · 重试        */
    BTN_HOME_SESSION_DISMISS,           /* 拼接失败卡 · 关闭        */
    BTN_RECV_LOG = 200,
    BTN_RECV_COPY_IP,
    /* searching */
    BTN_SEARCH_HOME = 300,
    /* found */
    BTN_FOUND_RESEARCH = 400,
    BTN_FOUND_MANUAL,
    /* not found */
    BTN_NF_CONTINUE = 500,
    BTN_NF_MANUAL,
    /* manual ip */
    BTN_MANUAL_CONNECT = 600,
    BTN_MANUAL_BACK,
    BTN_MANUAL_PASTE,
    BTN_PAGE_PREV,
    BTN_PAGE_NEXT,
    /* settings */
    BTN_SET_CODEC_BASE = 7000,          /* +0..3 */
    BTN_SET_HW = 7010,
    BTN_SET_QUALITY_HELP,               /* 画质与编码 card · ? help page */
    BTN_SET_QUALITY_DEC,
    BTN_SET_QUALITY_INC,
    BTN_SET_FPS_DEC,
    BTN_SET_FPS_INC,
    BTN_SET_BITRATE_DEC,
    BTN_SET_BITRATE_INC,
    BTN_SET_SCALE_BASE = 7020,          /* +0..2 */
    BTN_SET_CHROMA_BASE = 7030,         /* +0..1 */
    BTN_SET_CONSOLE = 7040,
    BTN_SET_LOGWIN,
    BTN_SET_OK = 7050,
    BTN_SET_RESET,
    BTN_SET_CANCEL = 7052,
    BTN_SET_AUTOSTART = 7053,
    BTN_SET_AUTORECV,
    /* update row: one id per ACTION, never per slot - a press and its release
     * must not be dispatched against a state that changed in between */
    BTN_SET_AUTOCHECK = 7055,           /* 自动检查更新 toggle */
    BTN_SET_UPD_CHECK,                  /* 检查更新 (and 重试 after a failed check) */
    BTN_SET_UPD_DL,                     /* 下载更新 (and 重试 after a failed download) */
    BTN_SET_UPD_CANCEL,                 /* 取消下载 */
    BTN_SET_UPD_INSTALL,                /* 立即安装 */
    BTN_SET_UPD_PAGE,                   /* 打开下载页 */
    BTN_SET_UPD_IGNORE,                 /* 忽略此版本 / 取消忽略 */
    BTN_UPD_NOTICE,                     /* home-screen update banner */
    /* 拼接文件投放 (both default on; copy-only) */
    BTN_SET_FILEDROP_ACCEPT = 7070,     /* 允许对端发送文件 */
    BTN_SET_FILEDROP_SEND,              /* 拖拽到边缘发送文件 */
    BTN_SET_FILEXFER_ACCEPT,            /* 允许文件传输（17086） */
    BTN_SET_FILEXFER_DETACH,            /* 文件传输窗口默认分离 */
    BTN_SET_CLIPBOARD,                  /* 连接时同步剪切板（17088） */
    /* history rows (drawn on the home screen under 接收/发送) */
    BTN_HIST_BASE = 5000,               /* row i: +i*10 +0 row / +1 投屏 / +2 扩展
                                         * / +3 拼接 / +4 删除 / +5 文件 */
    BTN_HIST_CLEAR = 5300,
    BTN_HIST_CANCEL,
    BTN_HIST_CONFIRM,
    BTN_DEV_BASE = 1000,                /* 可见槽位 * 10 + 1 投屏 / 2 扩展 / 3 拼接 / 5 文件 */
    /* 侧栏导航 */
    BTN_NAV_HOME = 8000,
    BTN_NAV_SETTINGS,
    /* Header appearance switcher. It shares the 8000 block with the nav ids
     * (8000..8001) — keep any new nav item below BTN_THEME_LIGHT. See
     * kThemeIds for how the three ids are dispatched. */
    BTN_THEME_LIGHT = 8020,
    BTN_THEME_DARK,
    BTN_THEME_SYSTEM,
    BTN_HDR_UPDATE,                     /* header 更新 button (only while a
                                         * release is waiting); matches against
                                         * nothing else, so it may sit outside
                                         * the kThemeIds table */
    BTN_HDR_MINIMIZE,                   /* custom caption buttons (Windows:
                                         * the native title bar is removed) */
    BTN_HDR_CLOSE,
    /* 拼接 direction: the live four-way switch on the home stitch card. The
     * id offset is the KvmSide value (left/top/bottom/right), not the on-screen
     * chip order, so id - base indexes the side tables. */
    BTN_STITCH_SWITCH_BASE = 9000,      /* +0..3 */

    /* authorization modals (receiver approval / sender password) */
    BTN_AUTH_ALLOW  = 9100,
    BTN_AUTH_DENY,
    BTN_PW_CONNECT  = 9110,
    BTN_PW_CANCEL,
    BTN_PW_SHOW,

    /* 分类导航和接收控件的编号互不重叠。 */
    BTN_SET_SECURITY = 8031,
    BTN_SET_QUALITY,
    BTN_SET_SHARING,
    BTN_SET_STARTUP,
    BTN_SET_UPDATES,
    BTN_SET_ALLOW_RECV = 8040,          /* 允许其他设备连接到此电脑 */
    BTN_SET_POLICY_OPEN,                /* 允许任意连接             */
    BTN_SET_POLICY_PASSWORD,            /* 仅允许密码连接           */
    BTN_SET_POLICY_MANUAL,              /* 每次手动授权             */
    BTN_SET_PW_EDIT,                    /* 设置 / 修改连接密码      */
    BTN_SETPW_OK      = 9120,           /* password editor modal */
    BTN_SETPW_CANCEL,
    BTN_SETPW_SHOW,
    BTN_SETPW_FIELD_A,
    BTN_DISCARD_KEEP = 9130,
    BTN_DISCARD_CONFIRM,

    /* Independent two-way file page. Slot ids address visible positions; the
     * data index adds that pane's scroll offset. */
    BTN_FILE_BACK = 9200,
    BTN_FILE_DETACH,                    /* 分离 / 合回 */
    BTN_FILE_LOCAL_HOME,
    BTN_FILE_LOCAL_BACK,
    BTN_FILE_LOCAL_UP,
    BTN_FILE_LOCAL_REFRESH,
    BTN_FILE_LOCAL_NEWDIR,
    BTN_FILE_LOCAL_HIDDEN,
    BTN_FILE_LOCAL_ROOTS,
    BTN_FILE_LOCAL_PATH,
    BTN_FILE_REMOTE_HOME,
    BTN_FILE_REMOTE_BACK,
    BTN_FILE_REMOTE_UP,
    BTN_FILE_REMOTE_REFRESH,
    BTN_FILE_REMOTE_NEWDIR,
    BTN_FILE_REMOTE_HIDDEN,
    BTN_FILE_REMOTE_ROOTS,
    BTN_FILE_REMOTE_PATH,
    BTN_FILE_UPLOAD,
    BTN_FILE_DOWNLOAD,
    BTN_FILE_CANCEL,
    BTN_FILE_RECONNECT,
    BTN_FILE_PAUSE,
    BTN_FILE_RESUME,
    BTN_FILE_CANCEL_ALL,
    BTN_FILE_CLEAR_DONE,
    BTN_FILE_LOCAL_ROW_BASE = 9300,     /* +0..FILE_VISIBLE_MAX-1 */
    BTN_FILE_REMOTE_ROW_BASE = 9312,
    BTN_FILE_LOCAL_CHECK_BASE = 9324,
    BTN_FILE_REMOTE_CHECK_BASE = 9336,
    BTN_FILE_LOCAL_CHECKALL = 9348,
    BTN_FILE_REMOTE_CHECKALL,
    BTN_FILE_TASK_LOCATE_BASE = 9350,   /* +0..5 */
    BTN_FILE_TASK_REMOVE_BASE = 9360,   /* +0..5 */
};

/* The file-page ranges are dispatched by first-match arithmetic; keep them
 * disjoint if FILE_VISIBLE_MAX or the task row count changes. */
static_assert(BTN_FILE_LOCAL_ROW_BASE + FILE_VISIBLE_MAX <=
                  BTN_FILE_REMOTE_ROW_BASE,
              "file row id ranges overlap");
static_assert(BTN_FILE_REMOTE_ROW_BASE + FILE_VISIBLE_MAX <=
                  BTN_FILE_LOCAL_CHECK_BASE,
              "file row/check id ranges overlap");
static_assert(BTN_FILE_LOCAL_CHECK_BASE + FILE_VISIBLE_MAX <=
                  BTN_FILE_REMOTE_CHECK_BASE,
              "file check id ranges overlap");
static_assert(BTN_FILE_REMOTE_CHECK_BASE + FILE_VISIBLE_MAX <=
                  BTN_FILE_LOCAL_CHECKALL,
              "file check/check-all id ranges overlap");
static_assert(BTN_FILE_LOCAL_CHECKALL + 1 <= BTN_FILE_TASK_LOCATE_BASE,
              "file check-all/task id ranges overlap");
static_assert(BTN_FILE_TASK_LOCATE_BASE + FILE_TASK_VISIBLE_MAX <=
                  BTN_FILE_TASK_REMOVE_BASE,
              "file task id ranges overlap");

/* 接收与安全 policy radios — kept outside the enum arithmetic so the three
 * policies cannot drift from auth.h's MivaraAuthMode values. */
static const int kAuthModeBtn[3] = {BTN_SET_POLICY_OPEN,
                                    BTN_SET_POLICY_PASSWORD,
                                    BTN_SET_POLICY_MANUAL};
static const char *kAuthModeKey[3] = {"open", "password", "manual"};

/* Appearance has a single control (the header switcher, 8020..8022), but its
 * ids are still matched against a table rather than derived by subtracting a
 * base. The derived form was written for two ranges (the header and the since-
 * removed settings 外观 card):
 *     (id >= BTN_SET_THEME_BASE) ? id - BTN_SET_THEME_BASE : id - BTN_THEME_LIGHT
 * Because that test was true for both ranges, every header click took the first
 * branch and indexed out of bounds, so the switcher appeared to jump to 亮色.
 * A table makes that class of bug impossible; keep it even with one range. */
struct ThemeIdEntry { int id; ThemeMode mode; };
static constexpr ThemeIdEntry kThemeIds[] = {
    {BTN_THEME_LIGHT,   ThemeMode::Light},
    {BTN_THEME_DARK,    ThemeMode::Dark},
    {BTN_THEME_SYSTEM,  ThemeMode::System},
};
static constexpr int kThemeIdCount = (int)(sizeof(kThemeIds) / sizeof(kThemeIds[0]));

/* Two entries sharing an id would be a collision — the kind that once turned
 * 「打开下载页」 into "switch to light". */
constexpr bool themeIdsAreDistinct()
{
    for (int i = 0; i < kThemeIdCount; i++)
        for (int j = i + 1; j < kThemeIdCount; j++)
            if (kThemeIds[i].id == kThemeIds[j].id) return false;
    return true;
}
static_assert(themeIdsAreDistinct(), "two appearance entries claim the same button id");

/* Visual variant. The fill/hover/press colours are resolved from the live
 * palette at draw time, so no colour literal is ever baked into a Button and
 * the old +/-22-channel hover arithmetic (which only looked right on the one
 * dark palette) is gone. */
enum BtnVariant {
    BTN_V_PRIMARY,     /* filled accent, onPrimary label                  */
    BTN_V_SECONDARY,   /* 次级操作，悬停时强调边界 */
    BTN_V_DANGER,      /* solid red, white label (DANGER_SOLID)           */
    BTN_V_LINK,        /* 停止接收、清理历史等操作，悬停时显示危险色 */
    BTN_V_CHOICE,
    BTN_V_MODE,        /* 设备行内的三种连接操作 */
    BTN_V_NAV,
    BTN_V_GHOST,       /* hit area only — the caller paints it            */
};

/* Tiny geometric glyphs drawn from the primitive set (see the icon helpers). */
enum GlyphId {
    GLYPH_NONE = 0,
    GLYPH_HOME,        /* 至 GLYPH_FILE_UNKNOWN 为等比线宽图标 */
    GLYPH_MIRROR,
    GLYPH_EXTEND,
    GLYPH_STITCH,
    GLYPH_TRASH,
    GLYPH_SEARCH,
    GLYPH_CHEVRON,
    GLYPH_CHEVRON_UP,
    GLYPH_LOCK,
    GLYPH_POWER,
    GLYPH_DOWNLOAD,
    GLYPH_CHECK,
    GLYPH_ARROW_LEFT,   /* file toolbar: 返回                     */
    GLYPH_ARROW_UP,     /* file toolbar: 上一级                   */
    GLYPH_ARROW_DOWN,
    GLYPH_PLUS,         /* file toolbar: 新建文件夹               */
    GLYPH_REFRESH,      /* 文件页刷新 / 头部：有可用更新           */
    GLYPH_FOLDER,       /* history / file page: directory         */
    GLYPH_FILE_IMAGE,   /* 文件类型图标（统一 16px 方框）           */
    GLYPH_FILE_VIDEO,
    GLYPH_FILE_AUDIO,
    GLYPH_FILE_ARCHIVE,
    GLYPH_FILE_DOC,
    GLYPH_FILE_CODE,
    GLYPH_FILE_EXE,
    GLYPH_FILE_UNKNOWN,
    GLYPH_MONITOR,
    GLYPH_SLIDERS,
    GLYPH_SUN,          /* appearance: 亮色                       */
    GLYPH_MOON,         /* appearance: 暗色                       */
    GLYPH_LOGO,         /* original overlapping-frame Mivara mark   */
};

struct Button {
    SDL_Rect    rect;
    std::string label;
    int         id;
    int         variant = BTN_V_SECONDARY;
    int         glyph   = GLYPH_NONE;
    bool        on      = false;      /* BTN_V_CHOICE: this cell is selected */
    bool        framed  = true;       /* BTN_V_CHOICE: draw the cell's own border */
    bool        enabled = true;
    TTF_Font   *font    = nullptr;    /* null = the variant's default size   */
};

struct ChildProc {
#ifdef _WIN32
    PROCESS_INFORMATION pi{};
    HANDLE stdout_read = nullptr;
    HANDLE stdin_write = nullptr;   /* SETP|… runtime reconfigure channel */
#else
    pid_t pid = -1;
    int stdout_fd = -1;
    int stdin_fd = -1;
#endif
    bool active = false;
    std::thread reader;
    /* Normal shutdown joins `reader` in stopReader(). A process that exits
     * through another path (a console control event started the exit before
     * the stop path ran) would otherwise destroy this global's joinable
     * std::thread during CRT teardown, which calls std::terminate — the
     * observed 0x40000015 abort. Detaching at exit is the safe fallback: the
     * process is going away anyway and the thread must not keep it alive. */
    ~ChildProc()
    {
        if (!reader.joinable()) return;
        try { reader.detach(); } catch (...) { /* exiting anyway */ }
    }
};

static bool childExited(ChildProc &child, const char *name);
static void setScreen(Screen s);

/* spawnChild flags: the control pipe and the visible console are independent.
 * A receiver ALWAYS gets the pipe — it speaks the --gui protocol over
 * stdin/stdout — so "no pipe + --gui" can no longer be constructed. The console
 * bit only decides whether a second, visible console window is allocated. */
enum { SPAWN_PIPES = 1u, SPAWN_CONSOLE = 2u };

/* Last-wins decoded STAT| payload. */
struct LiveStats {
    bool valid = false;
    std::string event, msg;
    std::string fps, kbps, codec, hw, mode, src, dst, quality, frames, t;
    std::string state;      /* event=stitch: waiting | local | remote | reconnecting */
    std::string side;       /* event=stitch: left | right | top | bottom */
    std::string retry;      /* event=stitch state=reconnecting: attempt number */
    std::string reason;     /* event=stitch state=reconnecting: loss token */
    std::string id;         /* event=auth: approval request id            */
    std::string dev, ip;    /* event=auth|start|stop: peer identity      */
    std::string dev_id;     /* event=start: receiver's persistent 32-hex id */
    std::string req;        /* event=auth: video (17081) | stitch (17084) | files (17086) */
    std::string policy;     /* receiver: open | password | manual        */
    std::string record;     /* receiver: ok | bad (password record)      */
    std::string svc;        /* 接收端的辅助服务标识 */
    std::string stage;      /* receiver: service startup stage           */
    std::string err;        /* receiver: service error token             */
    int         port = 0;   /* receiver: service port                    */
};

/* ── receive state (from the receiver's STAT lines) ───────────────────────
 * The home screen shows a low-weight status bar instead of a hero card, so
 * every state the receiver can be in needs a name here. RSV_OFF means the
 * receiver child is not running; RSV_FAILED keeps the error token until the
 * user retries. */
enum RecvState {
    RSV_OFF = 0,      /* 接收已关闭            */
    RSV_STARTING,     /* 正在开启              */
    RSV_WAITING,      /* 等待连接              */
    RSV_AUTH,         /* 等待授权              */
    RSV_STREAMING,    /* 正在接收              */
    RSV_FAILED        /* 开启失败              */
};

/* A manual-approval request from the receiver (event=auth, state=pending).
 * The receiver auto-denies after 30 s; the deadline here only stops the app
 * from showing a dialog the receiver has already given up on. */
struct AuthAsk {
    bool   open = false;
    long   id = 0;
    std::string dev, ip;
    std::string req;              /* "video" | "stitch" | "files" */
    Uint32 deadline = 0;
};

/* Sender-side password prompt (event=auth, state=need_password). */
struct PwAsk {
    bool   open = false;
    bool   show = false;          /* 显示密码 toggle */
    std::string text;
    std::string error;
    Uint32 deadline = 0;          /* sender gives up 120 s after asking */
};

/* 设置 → 接收与安全: the single-field password editor. Only the PBKDF2
 * record is kept; the plaintext is dropped as soon as it is hashed. */
struct SetPwAsk {
    bool   open = false;
    bool   show = false;
    std::string a, err;
};

/* Startup result of the auxiliary receivers (17083 端口 / 17084 拼接 / 17085 文件投放
 * / 17086 文件传输 / 17088 剪切板). The primary video listener (17081) is tracked
 * by RecvState: only its failure is 开启失败. A failed side service degrades
 * the receive state instead. */
struct RecvServiceState {
    int         state = -1;       /* -1 unknown · 0 ok · 1 fail · 2 na */
    int         port = 0;
    std::string err;              /* stable token (bind_failed, …) */
};
struct RecvServices {
    RecvServiceState ports, kvm, drop, files, clip;
    RecvServices()
    {
        ports.port = 17083;
        kvm.port = 17084;
        drop.port = 17085;
        files.port = FILEXFER_PORT;
        clip.port = 17088;
    }
};

/* A queued STAT line plus the receiver generation that produced it. Lines from
 * a previous receiver process must never resurrect 等待连接 after a stop. */
struct StatMsg {
    std::string line;
    bool        from_receiver = false;
    unsigned long epoch = 0;
};

/* ── globals ─────────────────────────────────────────────────────────────── */
static SDL_Window   *g_win   = nullptr;
static SDL_Renderer *g_ren   = nullptr;
static TTF_Font     *g_font  = nullptr;   /* FONT_BODY                     */
static TTF_Font     *g_fontL = nullptr;   /* FONT_DISPLAY                  */
static TTF_Font     *g_fontS = nullptr;   /* FONT_SMALL (log / captions)   */
static TTF_Font     *g_fontB = nullptr;   /* FONT_TITLE,  bold             */
static TTF_Font     *g_fontBS = nullptr;  /* FONT_SMALL,  bold (section hd) */

/* Display scale — see the "display scale" block further down. 1.0 until main()
 * resolves it, which is also what keeps the off-screen screenshot harness (it
 * never runs main) rendering at the raw 992x700 layout. */
static float         g_uiScale = 1.0f;

static SDL_Window   *g_log_win = nullptr;
static SDL_Renderer *g_log_ren = nullptr;
static bool          g_log_open = false;
static std::atomic<int> g_log_scroll{0};  /* lines scrolled up from bottom */

enum class StatusTone { Info, Success, Warning, Error };

static Screen                g_screen = SCR_HOME;
static Screen                g_session_screen = SCR_HOME; /* home-flow screen when browsing other tabs */
static std::vector<Button>   g_buttons;
static size_t                g_modal_button_begin = 0;
static std::string           g_manual_ip;
static bool                  g_manual_field_error = false;
static Screen                g_manual_origin = SCR_HOME;
static std::string           g_status_note;
static StatusTone            g_status_tone = StatusTone::Error;
static std::string           g_child_label;
static bool                  g_child_extend = false;
static int                   g_child_mode = SEND_MIRROR;
static bool                  g_history_recorded = false;
static bool                  g_sender_stop_requested = false;
static bool                  g_recv_details_open = false;
static int                   g_found_scroll = 0;
static int                   g_painted_found_scroll = 0;
static Screen                g_files_origin = SCR_HOME;

/* Independent file page. The target strings are owned here, not borrowed from
 * g_hist (history reloads can invalidate those references). */
/* One queued copy. Paths are captured when the user presses 发送, so later
 * navigation or a listing refresh cannot change what an item refers to. */
enum FileTaskState {
    FTS_QUEUED = 0,
    FTS_ACTIVE,
    FTS_DONE,
    FTS_FAILED,
    FTS_CANCELLED
};
struct FileTask {
    bool        upload = false;   /* true: local -> remote */
    std::string name;
    std::string source_dir;       /* display side */
    std::string dest_dir;         /* display side */
    std::string source_path;      /* absolute source used by the client op */
    std::string dest_path;        /* destination directory */
    uint64_t    size = 0;
    uint64_t    bytes = 0;
    uint64_t    total = 0;
    int         state = FTS_QUEUED;
    std::string detail;           /* final path on success, error otherwise */
};

static bool                  g_file_open = false;
static std::string           g_file_ip;
static std::string           g_file_name;        /* peer known at open */
static std::string           g_file_remote_name; /* announced by the service */
static std::string           g_file_local_name;  /* this machine */
static FtClientState         g_file_state = FT_CLIENT_DISCONNECTED;
static FtListing             g_file_local;
static FtListing             g_file_remote;
static int                   g_file_local_sel = -1;   /* entry index */
static int                   g_file_remote_sel = -1;
static int                   g_file_local_scroll = 0;  /* visible slot */
static int                   g_file_remote_scroll = 0;
static std::set<std::string> g_file_local_marks;       /* checked names */
static std::set<std::string> g_file_remote_marks;
static bool                  g_file_local_show_hidden = true;
static bool                  g_file_remote_show_hidden = true;
static std::vector<std::string> g_file_local_hist;
static std::vector<std::string> g_file_remote_hist;
static std::string           g_file_message;
static bool                  g_file_refresh_notice = false;
static bool                  g_file_refresh_pending = false;
static bool                  g_file_remote_push_pending = false;
static std::vector<FileTask> g_file_tasks;
static int                   g_file_task_active = -1;
static int                   g_file_task_scroll = 0;
static bool                  g_file_queue_paused = false;
static uint64_t              g_file_done_count = 0;
static int                   g_file_edit_side = -1;   /* -1, 0 local, 1 remote */
static std::string           g_file_edit_text;
static bool                  g_file_edit_select_all = false;
static Uint32                g_file_edit_blink = 0;
static SDL_Window           *g_file_win = nullptr;
static SDL_Renderer         *g_file_ren = nullptr;
static bool                  g_file_detached = false;
static std::vector<Button>   g_file_buttons;
static int                   g_file_hot = BTN_NONE;
static int                   g_file_press = BTN_NONE;
enum FileDragKind { FILE_DRAG_NONE = 0, FILE_DRAG_SPLIT, FILE_DRAG_COL };
static int    g_file_drag = FILE_DRAG_NONE;
static Uint32 g_file_drag_win = 0;          /* SDL windowID that owns the drag */
static bool   g_file_drag_detached = false;
static int    g_file_drag_x0 = 0, g_file_drag_y0 = 0;
static int    g_file_drag_extra0 = 0;
static int    g_file_drag_col_boundary = 0;
static int    g_file_drag_col_side = 0;
static int    g_file_drag_col_w0[4] = {0, 0, 0, 0};
static bool   g_file_split_hot = false;
static int    g_file_col_hot = -1;
static int    g_file_col_hot_side = -1;
static bool                  g_pw_file_transfer = false;
/* The single password modal can be claimed by the sender or the file client.
 * A request that arrives while the other owner holds it waits here instead of
 * being dropped or having its prompt closed by the other side's STAT lines. */
static bool                  g_pw_sender_pending = false;
static std::string           g_pw_sender_error;
static bool                  g_file_pw_pending = false;
static int                   g_mouse_clicks = 0;

static std::vector<DiscoveredDevice> g_devices;
static std::mutex                  g_dev_mtx;
static std::atomic<bool>           g_searching{false};
static std::atomic<bool>           g_search_cancel{false};
static std::atomic<int>            g_found_count{0};
static std::atomic<unsigned long>  g_search_generation{0};
static std::thread                 g_search_thread;
struct SearchUpdate {
    unsigned long generation = 0;
    DiscoveredDevice device{"", 0};
    bool finished = false;
};
static std::vector<SearchUpdate>   g_search_updates;

/* Repaint bookkeeping. The loop used to draw the whole UI every vsync tick —
 * measured at ~60 % of one core and 12 % of the GPU with the window idle — so
 * a frame is only painted when an event, a collected state change or an
 * animation asks for it (see the render gate in main). */
static bool   g_ui_dirty = true;            /* state changed since last paint */
static Uint32 g_last_frame_ms = 0;          /* SDL_GetTicks() of last paint  */

/* Background TCP preflight shared by launchStream() and the manual-IP flow.
 * A sleeping/lossy Wi-Fi peer can take seconds to answer a SYN; the probe
 * runs off the UI thread so the window keeps repainting and 停止 can cancel,
 * and its verdict is consumed by tickPendingProbe() in the main loop. */
enum class ProbeJobKind { Launch, ManualIp };
struct ProbeJob {
    uint64_t generation = 0;
    ProbeJobKind kind = ProbeJobKind::Launch;
    std::string ip;
    int probe_port = 0;
    std::atomic<bool> done{false};
    std::atomic<bool> cancel{false};
    TcpProbeStatus status = TcpProbeStatus::Timeout;
    std::thread worker;
    /* Snapshot used when a Launch job's probe succeeds. */
    std::string path;
    std::vector<std::string> args;
    unsigned spawn_flags = 0;
    bool stitch = false;
};
static std::shared_ptr<ProbeJob> g_probe_job;
static uint64_t g_probe_generation = 0;

static bool launchProbePending()
{
    return g_probe_job && g_probe_job->kind == ProbeJobKind::Launch;
}

static void cancelPendingProbe()
{
    ++g_probe_generation;
    if (g_probe_job) {
        auto job = g_probe_job;
        g_probe_job.reset();
        job->cancel.store(true, std::memory_order_relaxed);
        if (job->worker.joinable()) job->worker.join();
        g_ui_dirty = true;
    }
}

static void cancelManualProbeOnEdit()
{
    if (g_probe_job && g_probe_job->kind == ProbeJobKind::ManualIp) {
        cancelPendingProbe();
        if (g_status_note == "正在检测连接…") g_status_note.clear();
        g_status_tone = StatusTone::Info;
    }
}

static void startProbeJob(const std::shared_ptr<ProbeJob> &job)
{
    if (g_probe_job) cancelPendingProbe();
    job->generation = ++g_probe_generation;
    g_probe_job = job;
    job->worker = std::thread([job]() {
        job->status = probeTcpConnectionWithRetry(
            job->ip, job->probe_port, 2500, 3, 0, &job->cancel);
        job->done.store(true, std::memory_order_release);
    });
    g_ui_dirty = true;
}

static const char *tcpProbeStatusKey(TcpProbeStatus st)
{
    switch (st) {
    case TcpProbeStatus::Connected: return "connected";
    case TcpProbeStatus::Refused: return "refused";
    case TcpProbeStatus::Timeout: return "timeout";
    case TcpProbeStatus::Unreachable: return "unreachable";
    case TcpProbeStatus::Invalid: return "invalid";
    case TcpProbeStatus::Cancelled: return "cancelled";
    default: return "error";
    }
}

static std::string tcpProbeFailureText(TcpProbeStatus st, const std::string &ip,
                                       int port, bool stitch)
{
    const std::string endpoint = ip + ":" + std::to_string(port);
    switch (st) {
    case TcpProbeStatus::Refused:
        return "对方未开启接收（" + endpoint + " 拒绝连接）";
    case TcpProbeStatus::Timeout:
        return "连接超时（" + endpoint +
               " 无响应），请检查 Wi-Fi 信号或省电设置后重试";
    case TcpProbeStatus::Unreachable:
        return "网络不可达：" + ip + "，请检查网络连接";
    case TcpProbeStatus::Invalid:
        return "无法连接 " + endpoint + "（地址无效）";
    default:
        return stitch ? "无法连接 " + endpoint + "（对方需先启动接收）"
                      : "无法连接 " + endpoint;
    }
}

/* update check (the worker + state live in update.cpp; the UI polls) */
static bool   g_upd_auto_checked = false;   /* automatic check armed/scheduled */
static Uint32 g_upd_auto_at = 0;            /* SDL_GetTicks() deadline for it */
/* A successful check suppresses the next automatic one for 24 h; a failed
 * attempt only backs off for 30 min, so a transient network blip at launch
 * does not hide updates for a whole day. */
static const long long kUpdAutoOkSec = 86400;
static const long long kUpdAutoFailSec = 30 * 60;
static const Uint32    kUpdAutoRetryMs = 30u * 60u * 1000u;
static bool   g_upd_installing = false;     /* installer hand-over already begun */
static bool   g_upd_auto_install = false;   /* header button asked for the whole
                                             * download→install run */

static AppConfig g_cfg;                 /* live config */
static AppConfig g_cfg_edit;            /* SCR_SETTINGS working copy */
static AppConfig g_live_params;         /* params the running sender holds */
static std::string g_last_ip, g_last_name;
static std::string g_last_dev_id;       /* receiver's persistent id from event=start */
static int  g_last_port = 17081;
/* Direction passed to the running stitch controller before the first STAT
 * line reports one; the live side comes from g_stats.side. */
static int  g_stitch_launch_side = (int)KVM_SIDE_RIGHT;
static std::atomic<int> g_recv_state{RSV_OFF};
static std::atomic<unsigned long> g_recv_epoch{0}; /* incremented per launch/stop */
static std::mutex       g_recv_mtx;
static std::string      g_recv_policy = "manual";  /* open | password | manual */
static std::string      g_recv_peer;               /* device · ip of the session/request */
static std::string      g_recv_error;              /* last receiver error token */
static RecvServices     g_recv_services;           /* guarded by g_recv_mtx */
static Uint32           g_recv_started_at = 0;     /* SDL_GetTicks() of STARTING */
static AuthAsk          g_auth_ask;
static PwAsk            g_pw_ask;
static SetPwAsk         g_set_pw;
static bool             g_discard_open = false;
static bool             g_discard_to_home = false;
/* 分类是同一设置界面内的选中项，不进入屏幕导航栈。 */
enum class SettingsCategory { Security, Quality, Sharing, Startup, Updates };
static SettingsCategory g_settings_category = SettingsCategory::Security;
static bool g_settings_retry = false;

struct SettingsSection {
    SettingsCategory category;
    int id, glyph;
    const char *title;
};
static constexpr SettingsSection kSettingsSections[] = {
    {SettingsCategory::Security, BTN_SET_SECURITY, GLYPH_LOCK, "接收与安全"},
    {SettingsCategory::Quality,  BTN_SET_QUALITY,  GLYPH_MONITOR, "画质与编码"},
    {SettingsCategory::Sharing,  BTN_SET_SHARING,  GLYPH_FOLDER, "文件与剪切板"},
    {SettingsCategory::Startup,  BTN_SET_STARTUP,  GLYPH_POWER, "启动与诊断"},
    {SettingsCategory::Updates,  BTN_SET_UPDATES,  GLYPH_DOWNLOAD, "软件更新"},
};
static constexpr int kSettingsCount = sizeof(kSettingsSections) / sizeof(kSettingsSections[0]);
static constexpr int kConnectionSections = 3;

static SDL_Rect settingsMenuRow(int i)
{
    const int offset = i < kConnectionSections ? 0 : SET_MENU_GAP;
    return {BODY_X + SET_MENU_PAD, SET_CARD_Y + SET_MENU_PAD + i * SET_MENU_H + offset,
            SET_MENU_W - 2 * SET_MENU_PAD, SET_MENU_H};
}
static std::string      g_auth_wait_note;  /* sender: 等待授权 / 正在验证 */

/* Windows tray state. `g_hidden` means the main window is hidden but the
 * process (and its children) keep running; trayLive() is false on POSIX or
 * while the shell has not accepted the icon, in which case closing the window
 * exits as before. It is polled rather than cached because a slow shell can
 * finish adding the icon after trayInit's wait. */
static bool             g_hidden = false;
static std::string      g_tray_tip_last;
static bool             g_exit_requested = false;  /* UI asked to quit      */
static bool             g_exit_no_confirm = false; /* installer hand-over  */

/* STAT lines arrive on the child readers' threads; only the GUI thread may
 * touch SDL / the dialogs, so the readers enqueue and the loop drains. */
static std::mutex g_stat_q_mtx;
static std::deque<StatMsg> g_stat_q;
static std::vector<HistEntry> g_hist;
static int g_hist_scroll = 0;
/* 按 IP、端口和设备 ID 确认删除，避免弹窗期间历史重排或 IP 复用后删错设备。 */
static bool g_history_confirm = false;
static HistEntry g_pending_remove;  /* 空 IP 表示清空所有记录 */

static std::deque<std::string> g_log_lines;
static std::mutex              g_log_mtx;
static LiveStats               g_stats;
static std::mutex              g_stats_mtx;

static int g_hot = BTN_NONE;
static int g_press = BTN_NONE;

static ChildProc g_sender;
static ChildProc g_receiver;

/* ── 拼接 sides ──────────────────────────────────────────────────────────── */
/* Indexed by KvmSide (and the BTN_STITCH_*_BASE offsets). "左侧" = the peer
 * sits to the left of this machine, so that is also the edge the cursor must
 * leave through. */
static const char *kStitchSideKey[4]   = {"left", "right", "top", "bottom"};
static const char *kStitchSideLabel[4] = {"左侧", "右侧", "上方", "下方"};
/* On-screen chip order: 左侧 / 上方 / 下方 / 右侧. */
static const int kStitchSideOrder[4] = {
    KVM_SIDE_LEFT, KVM_SIDE_TOP, KVM_SIDE_BOTTOM, KVM_SIDE_RIGHT
};
static const char *kStitchEnterEdge[4] = {"左缘", "右缘", "上缘", "下缘"};
static const char *kStitchBackEdge[4]  = {"右缘", "左缘", "下缘", "上缘"};

static int stitchSideFromConfig()
{
    const int s = kvmSideFromKey(g_cfg.stitch_side.c_str());
    return s < 0 ? (int)KVM_SIDE_RIGHT : s;
}

/* Remembered side for one peer (device id first, stored address fallback);
 * the configured default applies only to a peer with no record yet. */
static int stitchSideForTarget(const std::string &dev_id,
                               const std::string &ip, int port)
{
    const int s = kvmSideFromKey(stitchSideGet(dev_id, ip, port).c_str());
    return s >= 0 ? s : stitchSideFromConfig();
}

/* The side the running controller reports; the side chosen at launch is the
 * fallback before the first STAT line. */
static int stitchSideCurrent()
{
    std::lock_guard<std::mutex> lk(g_stats_mtx);
    const int s = kvmSideFromKey(g_stats.side.c_str());
    return s >= 0 ? s : g_stitch_launch_side;
}

static bool sendToChild(ChildProc &child, const std::string &line);

/* Bind the side memory to the peer's device id once the controller reports
 * event=start (which carries the device id and the side in use). When discovery
 * matched nothing (e.g. the peer's IP just changed) but the device id has a
 * remembered side, switch the live session to it; a new device records the
 * side it started with. The stored address is refreshed every time so a later
 * launch from discovery can resolve the side before the handshake. */
static void stitchSideSyncOnStart(const LiveStats &s)
{
    if (g_child_mode != SEND_STITCH || g_last_ip.empty()) return;
    int cur = kvmSideFromKey(s.side.c_str());
    if (cur < 0) cur = g_stitch_launch_side;
    if (cur < 0 || cur > (int)KVM_SIDE_BOTTOM) cur = (int)KVM_SIDE_RIGHT;

    const std::string saved = stitchSideGet(g_last_dev_id, g_last_ip, g_last_port);
    const int savedSide = kvmSideFromKey(saved.c_str());
    if (savedSide >= 0 && savedSide != cur) {
        const std::string key = kStitchSideKey[savedSide];
        if (sendToChild(g_sender, "STITCH|side=" + key))
            g_stitch_launch_side = savedSide;
        /* A console-mode child has no stdin channel; it keeps the launch
         * side, but the device's stored ip/port/side is still refreshed. */
        stitchSideSet(g_last_dev_id, g_last_ip, g_last_port, key);
        return;
    }
    stitchSideSet(g_last_dev_id, g_last_ip, g_last_port, kStitchSideKey[cur]);
}

/* ── home layout ─────────────────────────────────────────────────────────── */
/* 发送会话、更新横幅和接收详情共用主页高度，历史列表仅显示放得下的完整行。 */
static bool homeSenderSession()
{
    return g_sender.active || launchProbePending();
}
/* A failed attempt keeps the same card (error, 日志, 重试, 关闭) instead of
 * falling back to the connect card: a first-ever failure has no history row
 * to retry from. */
static bool homeSenderFailed()
{
    return !g_sender.active && g_send_phase == SP_FAILED && !g_last_ip.empty();
}
static bool homeSessionCard()
{
    return homeSenderSession() || homeSenderFailed();
}
/* 同一帧的通知、按钮和绘制都用这一份快照，避免更新结果在帧中途改变布局。 */
static UpdateInfo g_frame_update;
static bool homeHasNotice();

static int homeCardY()
{
    return HEADER_H + 20 + (homeHasNotice() ? HOME_BAND_H + 12 : 0);
}
static int homeCardH()
{
    return homeSessionCard() ? HOME_SESSION_CARD_H : HOME_CARD_H;
}
static int homeRecvBarY()
{
    return homeCardY() + homeCardH() + 12;
}
static int homeRecvBarActY()
{
    return homeRecvBarY() + (RECV_BAR_H - RECV_BAR_ACT_H) / 2;
}
static int homeHistCardY()
{
    return RECV_INFO_Y + (g_recv_details_open ? RECV_DETAILS_H : 0) + 14;
}
static int homeHistVisible()
{
    const int space = HOME_BOTTOM - homeHistCardY() - HIST_HEADER_H - HIST_FOOT_H;
    return std::clamp(space / HIST_ROW_H, 1, HIST_VISIBLE);
}

/* ── paths & fonts ───────────────────────────────────────────────────────── */
static std::string exeDir()
{
#ifdef _WIN32
    char buf[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, buf, MAX_PATH);
    std::string p(buf);
    size_t s = p.find_last_of("\\/");
    return (s == std::string::npos) ? std::string(".") : p.substr(0, s);
#else
    char buf[PATH_MAX] = {};
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = 0;
        std::string p(buf);
        size_t s = p.find_last_of('/');
        return (s == std::string::npos) ? std::string(".") : p.substr(0, s);
    }
    return ".";
#endif
}

static TTF_Font *openFont(int size)
{
    static const char *candidates[] = {
        "C:/Windows/Fonts/msyh.ttc",       /* Microsoft YaHei       */
        "C:/Windows/Fonts/msyhbd.ttc",
        "C:/Windows/Fonts/simhei.ttf",     /* SimHei                */
        "C:/Windows/Fonts/simsun.ttc",     /* SimSun                */
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJK.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/System/Library/Fonts/PingFang.ttc",
        "/System/Library/Fonts/STHeiti Light.ttc",
        nullptr
    };
    for (int i = 0; candidates[i]; i++) {
        TTF_Font *f = TTF_OpenFont(candidates[i], size);
        if (f) return f;
    }
    return nullptr;
}

/* Bold face for titles / selected nav / button labels. Falls back to the
 * regular face, so hierarchy degrades to size+colour but never breaks. */
static TTF_Font *openFontBold(int size)
{
    static const char *candidates[] = {
        "C:/Windows/Fonts/msyhbd.ttc",     /* Microsoft YaHei Bold  */
        "C:/Windows/Fonts/msyh.ttc",
        "C:/Windows/Fonts/simhei.ttf",     /* SimHei is already bold-ish */
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
        "/System/Library/Fonts/PingFang.ttc",
        nullptr
    };
    for (int i = 0; candidates[i]; i++) {
        TTF_Font *f = TTF_OpenFont(candidates[i], size);
        if (f) return f;
    }
    return openFont(size);
}

/* ── text / shape drawing ────────────────────────────────────────────────── */
static const double UI_PI = 3.14159265358979323846;

enum TextAlign { ALIGN_LEFT = 0, ALIGN_CENTER, ALIGN_RIGHT };

/* ── display scale ─────────────────────────────────────────────────────────
 * The layout below is authored in a fixed 992x700 grid and every constant in
 * this file is in those LOGICAL units. On a scaled display SDL makes the
 * process per-monitor DPI aware by default, so the OS never bitmap-stretches
 * the window — which is exactly why the raw layout lands 1:1 in physical
 * pixels and, at 125%, draws the whole UI a quarter smaller than every other
 * window on screen. At that size a 13 px CJK glyph gets one pixel per stroke
 * and almost no room to antialias, which is what reads as "jagged".
 *
 * So the UI is drawn through one scale factor:
 *   - the window is created at WIN_* x scale physical pixels;
 *   - SDL_RenderSetScale scales every shape primitive, so the layout constants
 *     above stay untouched;
 *   - fonts are opened at size x scale and text blits itself 1:1 in device
 *     pixels (drawTextPx), because scaling a finished glyph texture — what
 *     SDL's own DPI scaling would do — is precisely what makes text blurry;
 *   - pointer coordinates are divided back into logical units at the event
 *     boundary, so hit rects keep matching what was painted.
 * Resolved once at startup; a window dragged to a monitor with a different
 * scale keeps the scale it was created with (cf. the theme's system poll).
 */
static int uiPx(int v) { return (int)std::lround((double)v * g_uiScale); }

/** Device pixel -> logical UI coordinate (pointer input).
 *
 * floor, not lround: the renderer paints a scaled rect as
 * [floor(x*s), ceil((x+w)*s)), so a device pixel p belongs to the logical unit
 * it is AT or past. Rounding to nearest instead over-rounds every odd device
 * pixel at s = 2 — p = x+w-1 maps to x+w — which shifts the whole hit region a
 * pixel left of the painted one, and on a row of edge-sharing cells (the 缩放 /
 * 色度 chips) that means clicking a cell's rightmost painted column selects its
 * neighbour. Measured over every button on every screen (test/uiprobe
 * `hitcover`): lround misses 1.5 % of painted pixels at 2x and 0.9 % at 1.25x,
 * floor misses 0 % at every integer scale and ~0.7 % at 1.25x. The residue is
 * inherent — at a fractional scale the painted rect spills up to one pixel left
 * of its logical cell, so that pixel is claimed by two controls and no scalar
 * mapping can resolve it. */
static int uiCoord(int px) { return (int)std::floor((double)px / g_uiScale); }

/** Logical edge -> the device pixel the shape layer starts/ends on.
 *
 * floor/ceil, not lround, and that pairing is load-bearing: the renderer paints
 * a scaled rect as [floor(x*s), ceil((x+w)*s)), so two shapes that share a
 * logical edge land on the SAME device pixel instead of each rounding to its
 * own. The rounded-rect bands below rely on it — round-to-nearest leaves a
 * one-pixel gap between the middle band and the corner masks at 1.25x. At
 * scale 1.0 both reduce to the identity. */
static int uiDevLo(int v) { return (int)std::floor((double)v * g_uiScale); }
static int uiDevHi(int v) { return (int)std::ceil((double)v * g_uiScale); }

static SDL_Rect uiDevRect(int x, int y, int w, int h)
{
    SDL_Rect r{uiDevLo(x), uiDevLo(y), 0, 0};
    r.w = uiDevHi(x + w) - r.x;
    r.h = uiDevHi(y + h) - r.y;
    return r;
}

/** Drops the render scale for the lifetime of a shape body.
 *
 * Every shape primitive from here down paints in DEVICE pixels, and has to: a
 * shape rasterised in logical units and then stretched by g_uiScale lands its
 * edges on fractional device pixels, which with no antialiasing turns a regular
 * staircase into an uneven one. Same save / force-1 / restore dance drawTextPx
 * does (:653-657), and the scopes nest, so a shape may call a shape. */
struct ScaleScope {
    SDL_Renderer *ren;
    float sx, sy;
    explicit ScaleScope(SDL_Renderer *r) : ren(r)
    {
        SDL_RenderGetScale(ren, &sx, &sy);
        SDL_RenderSetScale(ren, 1.0f, 1.0f);
    }
    ~ScaleScope() { SDL_RenderSetScale(ren, sx, sy); }
    ScaleScope(const ScaleScope &) = delete;
    ScaleScope &operator=(const ScaleScope &) = delete;
};

/* The colour most recently handed to setColor(). The shape layer needs it
 * because fillCircle/fillRoundRect are documented to draw "in the colour most
 * recently passed to setColor()" and several call sites rely on that (:802,
 * :844-845, :887, :2581, :2761). Carrying the colour through the mask cache
 * instead would have meant changing six signatures and every one of those
 * call sites for no behavioural gain. */
static SDL_Color g_drawColor{0x00, 0x00, 0x00, 0xFF};

static void setColor(SDL_Renderer *ren, SDL_Color c)
{
    g_drawColor = c;
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
}

static SDL_Color withAlpha(SDL_Color c, Uint8 a)
{
    c.a = a;
    return c;
}

/* The only two literal colours the UI may use: a toggle knob, and the wash that
 * shows hover (white over a dark label, black over a light one). Everything
 * else comes from THEME — see AGENTS.md. */
static const SDL_Color WHITE{0xFF, 0xFF, 0xFF, 0xFF};
static const SDL_Color BLACK{0x00, 0x00, 0x00, 0xFF};

/** Physical-pixel blit. The font is already rasterised at the display scale, so
 * the render scale is dropped for the copy — a glyph texture that gets scaled
 * again is exactly the blurry text this whole path exists to avoid. The caller
 * passes device pixels; every other helper in this file takes logical units. */
static void drawTextPx(SDL_Renderer *ren, const std::string &s, int px, int py,
                       SDL_Color c, TTF_Font *font, bool center)
{
    if (!ren || !font || s.empty()) return;
    SDL_Surface *surf = TTF_RenderUTF8_Blended(font, s.c_str(), c);
    if (!surf) return;
    SDL_Texture *tex = SDL_CreateTextureFromSurface(ren, surf);
    SDL_Rect dst{center ? px - surf->w / 2 : px, py, surf->w, surf->h};
    SDL_FreeSurface(surf);
    if (!tex) return;
    float sx = 1.0f, sy = 1.0f;
    SDL_RenderGetScale(ren, &sx, &sy);
    SDL_RenderSetScale(ren, 1.0f, 1.0f);
    SDL_RenderCopy(ren, tex, nullptr, &dst);
    SDL_RenderSetScale(ren, sx, sy);
    SDL_DestroyTexture(tex);
}

/** (x,y) is the TOP-LEFT of the rendered surface, in LOGICAL units. */
static void drawText(SDL_Renderer *ren, const std::string &s, int x, int y,
                     SDL_Color c, TTF_Font *font, bool center = false)
{
    drawTextPx(ren, s, uiPx(x), uiPx(y), c, font, center);
}

/** Vertically centred on cy, anchored horizontally by 'align'. LOGICAL units:
 * the metrics come back in device pixels (the font is scaled), so the anchor is
 * converted first and the centring happens in device space. */
static void drawTextV(SDL_Renderer *ren, const std::string &s, int x, int cy,
                      SDL_Color c, TTF_Font *font, int align = ALIGN_LEFT)
{
    if (!ren || !font || s.empty()) return;
    int w = 0, h = 0;
    if (TTF_SizeUTF8(font, s.c_str(), &w, &h) != 0) return;
    const int ax  = uiPx(x);
    const int acy = uiPx(cy);
    const int dx = (align == ALIGN_CENTER) ? ax - w / 2
                 : (align == ALIGN_RIGHT)  ? ax - w
                                           : ax;
    drawTextPx(ren, s, dx, acy - h / 2, c, font, false);
}

/** Vertically centred inside a rect; 'pad' insets the anchored edge. */
static void drawTextIn(SDL_Renderer *ren, const std::string &s, const SDL_Rect &rc,
                       SDL_Color c, TTF_Font *font,
                       int align = ALIGN_LEFT, int pad = 0)
{
    int x = (align == ALIGN_CENTER) ? rc.x + rc.w / 2
          : (align == ALIGN_RIGHT)  ? rc.x + rc.w - pad
                                    : rc.x + pad;
    drawTextV(ren, s, x, rc.y + rc.h / 2, c, font, align);
}

/* ── shape layer: device-native geometry + coverage antialiasing ───────────
 *
 * SDL's shape primitives — RenderDrawLine, RenderFillRect — are hard-edged:
 * no coverage, no antialiasing, anywhere. Every circle, every rounded corner
 * and every glyph in this file is built out of them, so at 1:1 the corners
 * already read as a staircase, and at a fractional display scale
 * (SDL_RenderSetScale(1.25) on a 125 % display) each logical scanline is
 * stretched to 1.25 device pixels, which the rasteriser resolves to one or two
 * rows depending on the fractional offset. Measured on the shipped backend
 * (SDL_RENDERER_ACCELERATED -> direct3d/D3D9): a 1-logical-px hairline that is
 * a uniform 1px at 1:1 comes out as 17 rows of 1px and 5 of 2px at 1.25x, and
 * the rounded-corner edge deviates 0.49 -> 0.82 px RMS from the true arc. Text
 * never had this problem because drawTextPx rasterises FreeType at DEVICE size
 * (:639-659); the shapes now get the same treatment, plus the coverage the
 * primitives never had.
 *
 * Each shape is rasterised ONCE, supersampled, into a coverage-only mask cached
 * per (renderer, kind, size), and drawn as a single tinted blit. Three
 * properties fall out of that and are worth stating because they are what make
 * it safe:
 *   - the mask carries COVERAGE ONLY — RGB is white, alpha is the shape.
 *     Colour arrives at blit time through SetTextureColorMod/AlphaMod, so no
 *     colour literal ever enters a mask and a theme switch needs no
 *     invalidation;
 *   - the mask is built by running the ORIGINAL primitive at MASK_SS x, so a
 *     glyph's hand-tuned maths (the 2px stems, the sun's ray blocks, the moon
 *     bite) is never re-authored — its silhouette cannot drift;
 *   - masks are per-renderer (an SDL texture belongs to the renderer that made
 *     it), so the log window gets its own cache — see closeLogWindow.
 *
 * 彩色图标和连接插画只复用缓存的生命周期，不按蒙版调色。
 */

/* Supersamples per axis when rasterising a mask. 4 gives 17 coverage levels,
 * which is what a corner arc needs to stop reading as a step; each build is
 * one-off per (kind, size) and the whole set is a few hundred kB. */
static const int MASK_SS = 4;

/* True only while a glyph mask is being rasterised. The public shape helpers
 * then draw their original hard-edged scanlines instead of recursing into the
 * mask cache, which is how a glyph body gets baked without being rewritten. */
static bool g_baking = false;

enum MaskKind { MK_DISC = 1, MK_CORNER, MK_RING, MK_GLYPH, MK_WARN, MK_BRAND, MK_SCENE };

/* (renderer, kind, a, b) -> texture. 'a' is a device radius, a glyph id or a
 * warning size; 'b' is a device thickness or size where the kind needs two
 * dimensions. Keyed by renderer because an SDL_Texture is bound to the
 * renderer that created it — blitting the log window's copy from the main
 * renderer (or the reverse) is undefined. */
static std::unordered_map<SDL_Renderer *,
                          std::unordered_map<long long, SDL_Texture *>> g_masks;

static long long maskKey(int kind, int a, int b)
{
    return ((long long)kind << 48) | ((long long)(a & 0xFFFFFF) << 24) |
           (long long)(b & 0xFFFFFF);
}

/** Drop a renderer's masks. Textures must go before their renderer does. */
static void dropMasks(SDL_Renderer *ren)
{
    auto it = g_masks.find(ren);
    if (it == g_masks.end()) return;
    for (auto &kv : it->second)
        if (kv.second) SDL_DestroyTexture(kv.second);
    g_masks.erase(it);
}

/** A throwaway supersampled canvas, cleared to transparent.
 *
 * The shape is painted at MASK_SS x by multiplying the GEOMETRY, not by
 * setting the render scale: the software backend scales a DrawLine's
 * coordinates but not its thickness, so a scaled scanline lands every
 * MASK_SS-th row and combs the shape, while at scale 1 the primitive's own
 * per-row loop covers every supersampled row. */
struct MaskCanvas {
    SDL_Surface  *surf = nullptr;
    SDL_Renderer *ren  = nullptr;
    MaskCanvas(int w, int h)
    {
        surf = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
        if (!surf) return;
        ren = SDL_CreateSoftwareRenderer(surf);
        if (!ren) return;
        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
        SDL_SetRenderDrawColor(ren, 0, 0, 0, 0);
        SDL_RenderClear(ren);
        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
        /* Ink colour for the bake. The clear above leaves the draw colour at
         * transparent black, and fillCircleRaw takes its colour from the
         * ambient setColor() rather than a parameter — without this the disc
         * bakes as alpha-0 lines and vanishes. */
        SDL_SetRenderDrawColor(ren, 0xFF, 0xFF, 0xFF, 0xFF);
    }
    ~MaskCanvas()
    {
        if (ren) { SDL_RenderFlush(ren); SDL_DestroyRenderer(ren); }
        if (surf) SDL_FreeSurface(surf);
    }
    MaskCanvas(const MaskCanvas &) = delete;
    MaskCanvas &operator=(const MaskCanvas &) = delete;
};

/** Supersampled ARGB -> coverage-only ARGB: RGB white, A = the ss x ss block
 * average at (i,j). The box filter is what turns the hard supersampled edges
 * into the coverage ramp.
 *
 * ss=1 is the "already a 0/255 silhouette" case (the glyph and warning masks,
 * which are baked at LOGICAL resolution and upscaled by the linear filter at
 * blit time). It must still go through here rather than hand the raw surface to
 * uploadMask: MaskCanvas clears to (0,0,0,0), so a transparent pixel would be
 * BLACK, and bilinear filtering at a fractional scale would then mix black into
 * the edge RGB — multiplying the glyph by its own coverage a second time and
 * leaving every antialiased edge muddy instead of a light tint of the ink. */
static SDL_Surface *coverageFrom(SDL_Surface *src, int w, int h, int ss = MASK_SS)
{
    if (!src || w <= 0 || h <= 0 || ss <= 0) return nullptr;
    SDL_Surface *out = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32,
                                                      SDL_PIXELFORMAT_ARGB8888);
    if (!out) return nullptr;
    SDL_LockSurface(src);
    SDL_LockSurface(out);
    const Uint32 *sp = (const Uint32 *)src->pixels;
    Uint32       *op = (Uint32 *)out->pixels;
    const int sstride = src->pitch / 4, ostride = out->pitch / 4;
    const int n = ss * ss;
    for (int j = 0; j < h; j++) {
        const int by = j * ss;
        for (int i = 0; i < w; i++) {
            const int bx = i * ss;
            int sum = 0;
            for (int sy = 0; sy < ss; sy++) {
                const Uint32 *row = sp + (size_t)(by + sy) * sstride + bx;
                for (int sx = 0; sx < ss; sx++)
                    sum += (int)((row[sx] >> 24) & 0xFF);
            }
            op[(size_t)j * ostride + i] =
                (Uint32)((Uint32)((sum + n / 2) / n) << 24) | 0x00FFFFFFu;
        }
    }
    SDL_UnlockSurface(out);
    SDL_UnlockSurface(src);
    return out;
}

/** Coverage surface -> a texture on 'ren'. The blend mode is set here rather
 * than left at SDL's default (NONE), which would paint the mask's transparent
 * pixels as opaque black. */
static SDL_Texture *uploadMask(SDL_Renderer *ren, SDL_Surface *cov, bool linear)
{
    if (!cov) return nullptr;
    SDL_Texture *tex = SDL_CreateTextureFromSurface(ren, cov);
    SDL_FreeSurface(cov);
    if (!tex) return nullptr;
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    if (linear) SDL_SetTextureScaleMode(tex, SDL_ScaleModeLinear);
    return tex;
}

/** One tinted mask blit, in DEVICE pixels — callers hold a ScaleScope.
 * final alpha = mask coverage x c.a / 255, which is why a translucent fill
 * (the shadow, the tint chips, the hairlines) composites correctly instead of
 * double-darkening where two shapes meet. */
static void blitMask(SDL_Renderer *ren, SDL_Texture *tex, int x, int y, int size,
                     SDL_Color c, SDL_RendererFlip flip = SDL_FLIP_NONE)
{
    if (!tex || size <= 0) return;
    SDL_SetTextureColorMod(tex, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(tex, c.a);
    SDL_Rect dst{x, y, size, size};
    SDL_RenderCopyEx(ren, tex, nullptr, &dst, 0.0, nullptr, flip);
}

/** Cached mask lookup, or a null texture if the build failed. */
static SDL_Texture *maskCacheGet(SDL_Renderer *ren, int kind, int a, int b,
                                 long long &key)
{
    key = maskKey(kind, a, b);
    auto &cache = g_masks[ren];
    auto it = cache.find(key);
    return (it == cache.end()) ? nullptr : it->second;
}

static SDL_Texture *maskCachePut(SDL_Renderer *ren, long long key, SDL_Surface *cov,
                                 bool linear = false)
{
    return g_masks[ren][key] = uploadMask(ren, cov, linear);
}

/* ── the shipped rasterisers, verbatim, in whatever units the renderer is in ─
 * Kept as the mask bakers so a shape's silhouette cannot drift from the one
 * that was hand-tuned on screen. */

static void fillCircleRaw(SDL_Renderer *ren, int cx, int cy, int rad)
{
    if (rad <= 0) return;
    for (int dy = -rad; dy <= rad; dy++) {
        int dx = (int)std::sqrt((float)(rad * rad - dy * dy));
        SDL_RenderDrawLine(ren, cx - dx, cy + dy, cx + dx, cy + dy);
    }
}

static void fillRoundRectRaw(SDL_Renderer *ren, SDL_Rect rc, int rad, SDL_Color c)
{
    if (rc.w <= 0 || rc.h <= 0) return;
    if (rad < 0) rad = 0;
    if (rad > rc.w / 2) rad = rc.w / 2;
    if (rad > rc.h / 2) rad = rc.h / 2;
    setColor(ren, c);
    if (rad == 0) { SDL_RenderFillRect(ren, &rc); return; }

    /* Straight band in the middle — one call, no overlap with the corners. */
    SDL_Rect mid{rc.x, rc.y + rad, rc.w, rc.h - rad * 2};
    if (mid.h > 0) SDL_RenderFillRect(ren, &mid);

    for (int i = 0; i < rad; i++) {
        /* dy = distance from the corner circle's centre, in pixel centres */
        int dy = rad - 1 - i;
        int dx = (int)(std::sqrt((double)(rad * rad - dy * dy)) + 0.5);
        int inset = rad - dx;
        SDL_RenderDrawLine(ren, rc.x + inset, rc.y + i,
                                rc.x + rc.w - 1 - inset, rc.y + i);
        SDL_RenderDrawLine(ren, rc.x + inset, rc.y + rc.h - 1 - i,
                                rc.x + rc.w - 1 - inset, rc.y + rc.h - 1 - i);
    }
}

/* ── mask bakers ─────────────────────────────────────────────────────────── */

/** A filled disc of device radius R. Built from the shipped fillCircle, so the
 * silhouette — including its one-pixel-wide poles, which is what a circle of
 * radius R in integer ROW space actually looks like — is unchanged. */
static SDL_Texture *discMask(SDL_Renderer *ren, int R)
{
    if (R <= 0) return nullptr;
    long long key;
    if (SDL_Texture *hit = maskCacheGet(ren, MK_DISC, R, 0, key)) return hit;

    const int n = 2 * R + 1;
    SDL_Surface *cov = nullptr;
    {
        MaskCanvas cv(n * MASK_SS, n * MASK_SS);
        if (cv.ren) {
            /* Centre the disc on the MIDDLE of output pixel R's supersample
             * block, not on its first canvas pixel. coverageFrom turns block
             * [4R,4R+4) into output pixel R, and blitMask puts that pixel on
             * the device pixel containing (cx,cy) — so the block's centre is
             * canvas 4R+MASK_SS/2. Baking at 4R instead leaves the disc 1.5
             * canvas px (0.375 device px) up-left of centre, which shows up as
             * a lopsided coverage ramp: measured centroid R-0.376 instead of R,
             * against R+0.126 for this placement (0.5 canvas px is the floor
             * for an odd-diameter disc). */
            fillCircleRaw(cv.ren, R * MASK_SS + MASK_SS / 2,
                                  R * MASK_SS + MASK_SS / 2, R * MASK_SS);
            cov = coverageFrom(cv.surf, n, n);
        }
    }
    return maskCachePut(ren, key, cov);
}

/** The TOP-LEFT quarter of a rounded rect of device radius R. The other three
 * corners are this one flipped, so one mask serves all four. */
static SDL_Texture *cornerMask(SDL_Renderer *ren, int R)
{
    if (R <= 0) return nullptr;
    long long key;
    if (SDL_Texture *hit = maskCacheGet(ren, MK_CORNER, R, 0, key)) return hit;

    SDL_Surface *cov = nullptr;
    {
        const int d = 2 * R * MASK_SS;
        MaskCanvas cv(d, d);
        if (cv.ren) {
            fillRoundRectRaw(cv.ren, SDL_Rect{0, 0, d, d}, R * MASK_SS, WHITE);
            cov = coverageFrom(cv.surf, R, R);
        }
    }
    return maskCachePut(ren, key, cov);
}

/** Half-extent of a ring mask, in device pixels — shared by the baker and the
 * blitter so the two can never disagree about the centre. */
static int ringHalf(int R, int thick)
{
    return R + (thick + 1) / 2 + 1;
}

/** A circle outline of device radius R and thickness 'thick'.
 *
 * Analytic rather than baked from the shipped 48-chord polygon: a 48-gon of
 * hard steps is exactly the artefact this layer exists to remove, and the ring
 * is a new shape with no hand-tuned silhouette to stay faithful to. */
static SDL_Texture *ringMask(SDL_Renderer *ren, int R, int thick)
{
    if (R <= 0) return nullptr;
    if (thick < 1) thick = 1;
    long long key;
    if (SDL_Texture *hit = maskCacheGet(ren, MK_RING, R, thick, key)) return hit;

    const int half = ringHalf(R, thick);
    const int n = 2 * half + 1;
    SDL_Surface *cov = SDL_CreateRGBSurfaceWithFormat(0, n, n, 32,
                                                      SDL_PIXELFORMAT_ARGB8888);
    if (!cov) return maskCachePut(ren, key, nullptr);
    SDL_LockSurface(cov);
    Uint32 *op = (Uint32 *)cov->pixels;
    const int stride = cov->pitch / 4;
    const double outer = R + thick * 0.5, inner = R - thick * 0.5;
    for (int j = 0; j < n; j++)
        for (int i = 0; i < n; i++) {
            const double dx = i - half, dy = j - half;
            const double d  = std::sqrt(dx * dx + dy * dy);
            /* signed distance -> coverage, one pixel wide each side */
            double a = 0.5 + (outer - d);
            if (a > 1.0) a = 1.0;
            if (a < 0.0) a = 0.0;
            double b = 0.5 + (d - inner);
            if (b > 1.0) b = 1.0;
            if (b < 0.0) b = 0.0;
            op[(size_t)j * stride + i] =
                ((Uint32)(a * b * 255.0 + 0.5) << 24) | 0x00FFFFFFu;
        }
    SDL_UnlockSurface(cov);
    return maskCachePut(ren, key, cov);
}

/* ── the public shape primitives ─────────────────────────────────────────── */

/** Fill a device rect at 'k' of the colour's own alpha. */
static void fillScaled(SDL_Renderer *ren, int x, int y, int w, int h,
                       SDL_Color c, double k)
{
    if (w <= 0 || h <= 0 || k <= 0.0) return;
    double a = (double)c.a * (k > 1.0 ? 1.0 : k) + 0.5;
    if (a < 1.0) return;
    SDL_Color s = c;
    s.a = (Uint8)(a > 255.0 ? 255.0 : a);
    SDL_SetRenderDrawColor(ren, s.r, s.g, s.b, s.a);
    SDL_Rect r{x, y, w, h};
    SDL_RenderFillRect(ren, &r);
}

/**
 * An axis-aligned rect with exact fractional-edge coverage, in DEVICE units.
 *
 * A plain RenderFillRect can only land on whole device pixels, so a 1-logical-px
 * hairline at 1.25x would be painted as two full-strength rows where it should
 * be one full row and one quarter-strength — 60 % too heavy, and the divider
 * stack would read as chunky on any fractional-DPI display. (Measured: as
 * shipped the stack came out 17 rows of 1px and 5 of 2px; snapping it to whole
 * pixels made it 22 rows of 2px — even, but wrong in weight. This gives a
 * uniform 1.25px.)
 *
 * Coverage of an axis-aligned rect is separable, and only the outermost device
 * row and column can be partial, so this is at most nine fills, not a mask.
 */
static void fillRectCov(SDL_Renderer *ren, double x0, double y0, double x1, double y1,
                        SDL_Color c)
{
    const int ix0 = (int)std::floor(x0), ix1 = (int)std::ceil(x1);
    const int iy0 = (int)std::floor(y0), iy1 = (int)std::ceil(y1);
    const int w = ix1 - ix0, h = iy1 - iy0;
    if (w <= 0 || h <= 0) return;

    /* Bands along one axis: {origin, length, coverage}. A single-pixel band has
     * no interior, so it carries the whole (<= 1) coverage itself. */
    int    o[3], len[3], n;
    double k[3];
    auto split = [&](int i0, int i1, int extent, double f0, double f1) {
        if (extent == 1) { o[0] = i0; len[0] = 1; k[0] = f1 - f0; return 1; }
        int m = 0;
        o[m] = i0; len[m] = 1; k[m] = i0 + 1 - f0; m++;
        if (extent > 2) { o[m] = i0 + 1; len[m] = extent - 2; k[m] = 1.0; m++; }
        o[m] = i1 - 1; len[m] = 1; k[m] = f1 - (i1 - 1); m++;
        return m;
    };
    const int nx = split(ix0, ix1, w, x0, x1), xo[3] = {o[0], o[1], o[2]};
    const int xl[3] = {len[0], len[1], len[2]};
    const double xk[3] = {k[0], k[1], k[2]};
    n = split(iy0, iy1, h, y0, y1);
    const int yo[3] = {o[0], o[1], o[2]};
    const int yl[3] = {len[0], len[1], len[2]};
    const double yk[3] = {k[0], k[1], k[2]};

    for (int j = 0; j < n; j++)
        for (int i = 0; i < nx; i++)
            fillScaled(ren, xo[i], yo[j], xl[i], yl[j], c, xk[i] * yk[j]);
}

/** Filled disc centred on (cx,cy), radius 'rad' LOGICAL units. Draws in the
 * colour most recently passed to setColor(). */
static void fillCircle(SDL_Renderer *ren, int cx, int cy, int rad)
{
    if (rad <= 0) return;
    if (g_baking) { fillCircleRaw(ren, cx, cy, rad); return; }
    const int R = uiPx(rad);
    if (R <= 0) return;
    ScaleScope scope(ren);
    blitMask(ren, discMask(ren, R), uiPx(cx) - R, uiPx(cy) - R, 2 * R + 1, g_drawColor);
}

/**
 * Rounded rect as three abutting device-aligned bands plus four corner masks.
 *
 * Not mid-rect + 2 side rects + 4 circles: that construction overlapped itself,
 * which is invisible at alpha 255 but paints visible darker seams wherever a
 * translucent fill is used (the tint chips, the shadow, the hairlines). The
 * bands here share their edges exactly — same uiDevLo/uiDevHi pair — so an
 * opaque fill is seamless and a translucent one is uniform. Honours c.a, so the
 * renderer must have SDL_BLENDMODE_BLEND set (done in initRenderer()).
 */
static void fillRoundRect(SDL_Renderer *ren, SDL_Rect rc, int rad, SDL_Color c)
{
    if (rc.w <= 0 || rc.h <= 0) return;
    if (rad < 0) rad = 0;
    if (rad > rc.w / 2) rad = rc.w / 2;
    if (rad > rc.h / 2) rad = rc.h / 2;
    if (g_baking) { fillRoundRectRaw(ren, rc, rad, c); return; }

    const SDL_Rect d = uiDevRect(rc.x, rc.y, rc.w, rc.h);
    if (d.w <= 0 || d.h <= 0) return;
    ScaleScope scope(ren);
    setColor(ren, c);

    int dr = uiPx(rad);
    if (dr > d.w / 2) dr = d.w / 2;
    if (dr > d.h / 2) dr = d.h / 2;
    /* No corners to butt against, so the edges can keep their fractional
     * coverage instead of snapping out to whole device pixels. */
    if (dr <= 0) {
        fillRectCov(ren, rc.x * g_uiScale, rc.y * g_uiScale,
                    (rc.x + rc.w) * g_uiScale, (rc.y + rc.h) * g_uiScale, c);
        return;
    }

    const SDL_Rect mid{d.x, d.y + dr, d.w, d.h - 2 * dr};
    const SDL_Rect top{d.x + dr, d.y, d.w - 2 * dr, dr};
    const SDL_Rect bot{d.x + dr, d.y + d.h - dr, d.w - 2 * dr, dr};
    if (mid.h > 0) SDL_RenderFillRect(ren, &mid);
    if (top.w > 0) {
        SDL_RenderFillRect(ren, &top);
        SDL_RenderFillRect(ren, &bot);
    }

    SDL_Texture *cm = cornerMask(ren, dr);
    if (!cm) return;
    const int x1 = d.x + d.w - dr, y1 = d.y + d.h - dr;
    blitMask(ren, cm, d.x, d.y, dr, c);
    blitMask(ren, cm, x1,  d.y, dr, c, SDL_FLIP_HORIZONTAL);
    blitMask(ren, cm, d.x, y1,  dr, c, SDL_FLIP_VERTICAL);
    blitMask(ren, cm, x1,  y1,  dr, c,
             (SDL_RendererFlip)(SDL_FLIP_HORIZONTAL | SDL_FLIP_VERTICAL));
}

static void drawRoundRect(SDL_Renderer *ren, SDL_Rect rc, int rad,
                          SDL_Color fill, SDL_Color border)
{
    fillRoundRect(ren, rc, rad, border);
    SDL_Rect in{rc.x + 1, rc.y + 1, rc.w - 2, rc.h - 2};
    if (in.w > 0 && in.h > 0)
        fillRoundRect(ren, in, rad > 0 ? rad - 1 : 0, fill);
}

/* 分隔线负责区分面板，阴影只在底边稍微加深。 */
static void drawCard(SDL_Renderer *ren, SDL_Rect rc, int rad)
{
    fillRoundRect(ren, {rc.x, rc.y + 2, rc.w, rc.h}, rad, THEME.shadow);
    drawRoundRect(ren, rc, rad, THEME.surface, THEME.line);
}

/** A 1px divider at 25% — a full-strength rule would read as a control edge. */
static void drawHairline(SDL_Renderer *ren, int x, int y, int w, int h, SDL_Color c)
{
    SDL_Color d = c;
    d.a = 0x40;
    fillRoundRect(ren, SDL_Rect{x, y, w, h}, 0, d);
}

/** 1px-ish circle outline. Was 48 hard line segments (SDL has no arc
 * primitive); now a cached annulus mask, which is rounder and one draw call. */
static void drawRing(SDL_Renderer *ren, int cx, int cy, int r, SDL_Color c)
{
    if (r <= 0) return;
    const int R = uiPx(r);
    const int thick = uiPx(1);
    if (R <= 0) return;
    ScaleScope scope(ren);
    SDL_Texture *m = ringMask(ren, R, thick);
    if (!m) return;
    const int half = ringHalf(R, thick);
    blitMask(ren, m, uiPx(cx) - half, uiPx(cy) - half, 2 * half + 1, c);
}

/** iOS-style toggle. The OFF track uses the border token: at surfaceAlt or
 * press the white knob had almost no edge against the card behind it. */
static void drawToggle(SDL_Renderer *ren, SDL_Rect rc, bool on)
{
    int rad = rc.h / 2;
    fillRoundRect(ren, rc, rad, on ? SWITCH_ON : THEME.border);
    setColor(ren, WHITE);
    fillCircle(ren, on ? rc.x + rc.w - rad : rc.x + rad, rc.y + rad, rad - 2);
}

/* ── icons ────────────────────────────────────────────────────────────────
 * Glyphs are centred on (cx, cy) in a nominal size box and painted through
 * the same coverage-mask path as the rest of the interface.
 */
/* 在字形的独立蒙版里挖空，不用背景色模拟镂空。 */
static void glyphCutout(SDL_Renderer *ren, SDL_Rect r, int rad)
{
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
    fillRoundRectRaw(ren, r, rad, SDL_Color{0, 0, 0, 0});
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
}

static void glyphMonitor(SDL_Renderer *ren, int cx, int cy, int size, SDL_Color c)
{
    const int x = cx - size / 2, y = cy - size / 2 + 1, h = size - 5;
    fillRoundRect(ren, {x, y, size, h}, 3, c);
    glyphCutout(ren, {x + 2, y + 2, size - 4, h - 4}, 1);
    fillRoundRect(ren, {cx - 1, y + h, 2, 3}, 0, c);
    fillRoundRect(ren, {cx - size / 4, y + h + 2, size / 2, 2}, 1, c);
}

static void glyphLogo(SDL_Renderer *ren, int cx, int cy, int size, SDL_Color c)
{
    const int left = cx - size / 2, top = cy - size / 2;
    auto s = [&](int v) { return (int)std::lround(v * size / 256.0); };
    auto rc = [&](int x, int y, int w, int h) {
        return SDL_Rect{left + s(x), top + s(y), s(w), s(h)};
    };
    auto frame = [&](int x, int y, int w, int h, int rad) {
        const SDL_Rect outer = rc(x, y, w, h);
        const int stroke = s(16);
        fillRoundRect(ren, outer, s(rad), c);
        glyphCutout(ren, SDL_Rect{outer.x + stroke, outer.y + stroke,
                       outer.w - 2 * stroke, outer.h - 2 * stroke},
              std::max(1, s(rad) - stroke));
    };
    frame(32, 32, 136, 136, 22);
    glyphCutout(ren, rc(80, 80, 152, 152), s(30));
    frame(88, 88, 136, 136, 22);
}

/* 18 格等比线稿的圆头笔画：沿线段按 ≤0.5 画布像素的步距盖章圆帽，再交给
 * MASK_SS 超采样烘焙，斜线与圆弧因此和轴对齐矩形一样得到平滑抗锯齿。 */
static int glyphUnit(int size, double v)
{
    return (int)std::lround(v * size / 18.0);
}

/* 圆盘逐行 fill-rect：蒙版烘焙开启 BLEND，fillCircleRaw 在圆盘两极用
 * 起止点重合的 SDL_RenderDrawLine 画单像素行，会被 SDL 丢弃，令横笔比竖笔
 * 薄半像素；fillRect 对 1px 行同样有效，圆盘保持上下左右对称。 */
static void glyphStampDisc(SDL_Renderer *ren, int cx, int cy, int rad)
{
    if (rad <= 0) return;
    for (int dy = -rad; dy <= rad; ++dy) {
        const int dx = (int)std::sqrt((float)(rad * rad - dy * dy));
        SDL_Rect row{cx - dx, cy + dy, 2 * dx + 1, 1};
        SDL_RenderFillRect(ren, &row);
    }
}

static void glyphStrokeLine(SDL_Renderer *ren, int cx, int cy, int size,
                            double x0, double y0, double x1, double y1)
{
    const int cap = std::max(1, glyphUnit(size, 2.0) / 2);
    const double dx = x1 - x0, dy = y1 - y0;
    const double len = std::hypot(dx, dy) * size / 18.0;
    const int steps = std::max(1, (int)std::ceil(len / 0.5));
    for (int s = 0; s <= steps; ++s) {
        const double t = (double)s / steps;
        glyphStampDisc(ren, cx + glyphUnit(size, x0 + dx * t),
                       cy + glyphUnit(size, y0 + dy * t), cap);
    }
}

static void glyphStrokeArc(SDL_Renderer *ren, int cx, int cy, int size,
                           double ox, double oy, double r,
                           double a0, double a1)
{
    const double kPi = 3.14159265358979;
    const double span = std::abs(a1 - a0) * (kPi / 180.0);
    const int seg = std::max(8, (int)std::ceil(span * r * size / 18.0 / 0.5));
    double px = 0, py = 0;
    for (int i = 0; i <= seg; ++i) {
        const double a = (a0 + (a1 - a0) * i / seg) * (kPi / 180.0);
        const double x = ox + std::cos(a) * r;
        const double y = oy + std::sin(a) * r;
        if (i) glyphStrokeLine(ren, cx, cy, size, px, py, x, y);
        px = x; py = y;
    }
}

/* 18 格图标镂空（透明色 + 不混合，写到烘焙蒙版上就是挖空）：与墨迹共用
 * 同一套圆盘/圆头线/扫描线多边形几何，保证边缘在 4× 超采样下一致。 */
static void glyphCutDisc(SDL_Renderer *ren, int cx, int cy, int rad)
{
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 0);
    glyphStampDisc(ren, cx, cy, rad);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
}

static void glyphCutStroke(SDL_Renderer *ren, int cx, int cy, int size,
                           double x0, double y0, double x1, double y1)
{
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 0);
    glyphStrokeLine(ren, cx, cy, size, x0, y0, x1, y1);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
}

static void glyphCutPoly(SDL_Renderer *ren, const std::vector<SDL_Point> &pts)
{
    if (pts.size() < 3) return;
    int ymin = pts[0].y, ymax = pts[0].y;
    for (const SDL_Point &p : pts) {
        ymin = std::min(ymin, p.y);
        ymax = std::max(ymax, p.y);
    }
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 0);
    std::vector<double> xs;
    for (int y = ymin; y <= ymax; ++y) {
        const double yc = y + 0.5;
        xs.clear();
        for (size_t i = 0; i < pts.size(); ++i) {
            const SDL_Point &a = pts[i], &b = pts[(i + 1) % pts.size()];
            if (a.y == b.y) continue;
            const int lo = std::min(a.y, b.y), hi = std::max(a.y, b.y);
            if (yc >= lo && yc < hi)
                xs.push_back(a.x + (yc - a.y) * (b.x - a.x) / (b.y - a.y));
        }
        std::sort(xs.begin(), xs.end());
        for (size_t i = 0; i + 1 < xs.size(); i += 2) {
            const int x0 = (int)std::ceil(xs[i] - 0.5);
            const int x1 = (int)std::floor(xs[i + 1] - 0.5);
            if (x0 <= x1) {
                SDL_Rect row{x0, y, x1 - x0 + 1, 1};
                SDL_RenderFillRect(ren, &row);
            }
        }
    }
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
}

static void glyphSliders(SDL_Renderer *ren, int cx, int cy, int size, SDL_Color c)
{
    int w = size;
    int x0 = cx - w / 2;
    int y1 = cy - size / 4, y2 = cy + size / 4;
    setColor(ren, c);
    for (int i = 0; i < 2; i++) {
        SDL_RenderDrawLine(ren, x0, y1 + i, x0 + w, y1 + i);
        SDL_RenderDrawLine(ren, x0, y2 + i, x0 + w, y2 + i);
    }
    fillCircle(ren, x0 + w / 3, y1, 3);
    fillCircle(ren, x0 + (w * 2) / 3, y2, 3);
}

/* ── appearance glyphs ────────────────────────────────────────────────────
 * Sun and moon for the header switcher; 跟随系统 reuses the monitor, which is
 * the desktop convention (Windows Terminal, VS Code, Chrome, Firefox all mark
 * their "system" option with a display) and is a good deal more legible at this
 * size than macOS's half-filled circle. Neither glyph needs a knockout colour —
 * the moon is subtracted geometrically — which matters because they sit on a
 * cell whose fill changes with the selected / hovered / pressed state, so a
 * knockout would have to be told which of six backgrounds to punch through.
 */
static void glyphSun(SDL_Renderer *ren, int cx, int cy, int size, SDL_Color c)
{
    /* The core is deliberately small: at size/4 the rays came out shorter than
     * the disc was wide and the mark read as a dashed circle rather than a sun. */
    const int core = (size / 6 > 2) ? size / 6 : 2;
    const int r0   = core + 1;          /* rays start at the core's edge       */
    const int r1   = size / 2;          /* ...and stop at the nominal box      */
    setColor(ren, c);
    fillCircle(ren, cx, cy, core);
    /* Rays are 2x2 blocks stamped along the direction rather than two parallel
     * 1px lines: on the diagonals the two lines land 1.41 px apart and leave a
     * visibly dashed, lighter ray, so the eight rays did not match in weight. */
    for (int i = 0; i < 8; i++) {
        const double a  = UI_PI * i / 4.0;
        const double ca = std::cos(a), sa = std::sin(a);
        for (int t = r0; t <= r1; t++) {
            SDL_Rect px{cx + (int)std::lround(ca * t), cy + (int)std::lround(sa * t), 2, 2};
            SDL_RenderFillRect(ren, &px);
        }
    }
}

static void glyphMoon(SDL_Renderer *ren, int cx, int cy, int size, SDL_Color c)
{
    const int r  = size / 2;
    const int bx = cx + (r * 5) / 10;   /* the bite, up and to the right        */
    const int by = cy - (r * 15) / 100;
    setColor(ren, c);
    for (int y = -r; y <= r; y++) {
        const int a = (int)std::sqrt((double)(r * r - y * y));
        int lo = cx - a, hi = cx + a;
        const int d = (cy + y) - by;
        if (std::abs(d) <= r) {
            const int b  = (int)std::sqrt((double)(r * r - d * d));
            const int bl = bx - b, bh = bx + b;
            if (bl <= lo && bh >= hi)     continue;        /* row fully eaten  */
            else if (bl <= lo)            lo = bh + 1;     /* eaten from left  */
            else if (bh >= hi)            hi = bl - 1;     /* eaten from right */
            else if (bl - lo >= hi - bh)  hi = bl - 1;     /* split: keep wider*/
            else                          lo = bh + 1;
        }
        if (lo <= hi) SDL_RenderDrawLine(ren, lo, cy + y, hi, cy + y);
    }
}

/** The warning triangle's ink, as a COVERAGE mask: white where the mark is,
 * transparent where the exclamation punches through. The knockout is written
 * with blending off rather than painted in the surface colour — a mask has no
 * colour to paint it with, and the screen code lays the real knockout rects
 * over the blitted triangle afterwards. 'u' is one logical unit in canvas
 * units, so the 3px bar and dot stay 3 logical px wide at any supersampling. */
static void warningInk(SDL_Renderer *ren, int cx, int cy, int size, int u)
{
    int top = cy - size / 2, bot = cy + size / 2;
    int half = size / 2;
    setColor(ren, WHITE);
    for (int y = top; y <= bot; y++) {
        int w = (y - top) * half / size;
        SDL_RenderDrawLine(ren, cx - w, y, cx + w, y);
    }
    SDL_BlendMode prev;
    SDL_GetRenderDrawBlendMode(ren, &prev);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 0);
    SDL_Rect bar{cx - u, cy - size / 4, 3 * u, size / 2};
    SDL_Rect dot{cx - u, cy + size / 3, 3 * u, 3 * u};
    SDL_RenderFillRect(ren, &bar);
    SDL_RenderFillRect(ren, &dot);
    SDL_SetRenderDrawBlendMode(ren, prev);
}

/* ── glyph masks ─────────────────────────────────────────────────────────── */

/** Half-extent, in LOGICAL units, of the square a glyph is baked into.
 *
 * Glyphs are centred on (cx,cy) but several overrun the nominal 'size' box —
 * the power symbol's stem starts 2px above it and the update arrow's head
 * reaches ~0.8x size from the centre — so the box is generous rather than
 * tight, and the wasted transparent margin costs nothing (the mask is cached). */
static int glyphHalf(int size)
{
    return (size * 4) / 5 + 3;
}

/** Ink only: draws a glyph body centred on (cx,cy) in whatever units the
 * renderer is in. Used by the mask baker and never by the screen code, which
 * blits the baked mask instead. */
static void paintGlyph(SDL_Renderer *ren, int glyph, int cx, int cy, int size)
{
    switch (glyph) {
    case GLYPH_HOME:
    case GLYPH_MIRROR:
    case GLYPH_EXTEND:
    case GLYPH_STITCH:
    case GLYPH_TRASH:
    case GLYPH_CHECK:
    case GLYPH_CHEVRON:
    case GLYPH_CHEVRON_UP:
    case GLYPH_LOCK:
    case GLYPH_POWER:
    case GLYPH_DOWNLOAD:
    case GLYPH_SEARCH:
    case GLYPH_ARROW_LEFT:
    case GLYPH_ARROW_UP:
    case GLYPH_ARROW_DOWN:
    case GLYPH_PLUS:
    case GLYPH_REFRESH:
    case GLYPH_FOLDER:
    case GLYPH_FILE_IMAGE:
    case GLYPH_FILE_VIDEO:
    case GLYPH_FILE_AUDIO:
    case GLYPH_FILE_ARCHIVE:
    case GLYPH_FILE_DOC:
    case GLYPH_FILE_CODE:
    case GLYPH_FILE_EXE:
    case GLYPH_FILE_UNKNOWN: {
        /* 这些小图标按 18 格绘制，线宽随图标等比缩放。 */
        auto at = [size](int v) { return (int)std::lround(v * size / 18.0); };
        auto atf = [size](double v) { return (int)std::lround(v * size / 18.0); };
        auto box = [&](int x, int y, int w, int h, int r = 1) {
            fillRoundRect(ren, {cx + at(x), cy + at(y), at(w), at(h)}, at(r), WHITE);
        };
        auto boxf = [&](double x, double y, double w, double h, double r) {
            fillRoundRect(ren, {cx + atf(x), cy + atf(y), atf(w), atf(h)},
                          atf(r), WHITE);
        };
        auto cutf = [&](double x, double y, double w, double h, double r) {
            glyphCutout(ren, {cx + atf(x), cy + atf(y), atf(w), atf(h)}, atf(r));
        };
        auto cutDisc = [&](double x, double y, double r) {
            glyphCutDisc(ren, cx + atf(x), cy + atf(y), atf(r));
        };
        auto cutLine = [&](double x0, double y0, double x1, double y1) {
            glyphCutStroke(ren, cx, cy, size, x0, y0, x1, y1);
        };
        auto cutPoly = [&](std::initializer_list<std::pair<double, double>> pts) {
            std::vector<SDL_Point> px;
            px.reserve(pts.size());
            for (const auto &p : pts)
                px.push_back(SDL_Point{cx + atf(p.first), cy + atf(p.second)});
            glyphCutPoly(ren, px);
        };
        auto frame = [&](int x, int y, int w, int h, int r) {
            box(x, y, w, h, r);
            glyphCutout(ren, {cx + at(x + 2), cy + at(y + 2), at(w - 4), at(h - 4)},
                        at(r - 2));
        };
        if (glyph == GLYPH_HOME) {
            box(-7, -1, 14, 10, 2);
            glyphCutout(ren, {cx + at(-5), cy + at(-2), at(10), at(9)}, 0);
            box(-2, 2, 4, 6);
            for (int i = -8; i <= 8; ++i)
                box(i - 1, std::abs(i) - 9, 2, 3);
        } else if (glyph == GLYPH_LOCK) {
            frame(-5, -9, 10, 14, 5);
            frame(-7, -2, 14, 11, 3);
            box(-1, 2, 2, 3);
        } else if (glyph == GLYPH_POWER) {
            frame(-8, -7, 16, 16, 8);
            glyphCutout(ren, {cx + at(-4), cy + at(-8), at(8), at(5)}, 0);
            box(-1, -9, 2, 10);
        } else if (glyph == GLYPH_DOWNLOAD) {
            box(-1, -8, 2, 11);
            for (int i = -5; i <= 5; ++i) box(i - 1, 2 - std::abs(i), 3, 3);
            box(-8, 7, 16, 2);
            box(-8, 4, 2, 5); box(6, 4, 2, 5);
        } else if (glyph == GLYPH_MIRROR) {
            frame(-9, -7, 14, 11, 2);
            frame(-5, -3, 14, 11, 2);
        } else if (glyph == GLYPH_EXTEND) {
            frame(-9, -6, 12, 12, 2);
            box(4, -6, 5, 2); box(7, -5, 2, 10); box(4, 4, 5, 2);
        } else if (glyph == GLYPH_STITCH) {
            frame(-6, -9, 12, 18, 6);
            box(-1, -5, 2, 5);
        } else if (glyph == GLYPH_TRASH) {
            frame(-6, -5, 12, 13, 2);
            box(-8, -6, 16, 2); box(-3, -8, 6, 2);
            box(-1, -1, 2, 5);
        } else if (glyph == GLYPH_CHEVRON || glyph == GLYPH_CHEVRON_UP || glyph == GLYPH_CHECK) {
            const int x = glyph == GLYPH_CHECK ? -2 : 0;
            const int y = glyph == GLYPH_CHECK ? 5 : 2;
            for (int i = -5; i <= (glyph == GLYPH_CHECK ? 9 : 5); ++i) {
                const int dy = y - std::abs(i);
                box(x + i - 1, glyph == GLYPH_CHEVRON_UP ? -dy - 2 : dy, 3, 3);
            }
        } else if (glyph == GLYPH_ARROW_LEFT) {
            /* 文件工具栏：同一套 2 单位圆头笔画，返回与上一级互为 90° 旋转。 */
            setColor(ren, WHITE);
            glyphStrokeLine(ren, cx, cy, size, 6.75, 0.0, -6.75, 0.0);
            glyphStrokeLine(ren, cx, cy, size, -6.75, 0.0, -1.5, -5.25);
            glyphStrokeLine(ren, cx, cy, size, -6.75, 0.0, -1.5, 5.25);
        } else if (glyph == GLYPH_ARROW_UP || glyph == GLYPH_ARROW_DOWN) {
            const double tip = glyph == GLYPH_ARROW_UP ? -6.75 : 6.75;
            const double wing = tip + (glyph == GLYPH_ARROW_UP ? 5.25 : -5.25);
            setColor(ren, WHITE);
            glyphStrokeLine(ren, cx, cy, size, 0.0, -tip, 0.0, tip);
            glyphStrokeLine(ren, cx, cy, size, 0.0, tip, -5.25, wing);
            glyphStrokeLine(ren, cx, cy, size, 0.0, tip, 5.25, wing);
        } else if (glyph == GLYPH_PLUS) {
            setColor(ren, WHITE);
            glyphStrokeLine(ren, cx, cy, size, -6.5, 0.0, 6.5, 0.0);
            glyphStrokeLine(ren, cx, cy, size, 0.0, -6.5, 0.0, 6.5);
        } else if (glyph == GLYPH_REFRESH) {
            /* 顺时针单弧 + 两枚圆头倒钩：开口约 50° 居中于 3 点钟方向，
             * 45° 倒钩与返回/上一级同源，整枚按墨量重心略作光学居中。 */
            const double kPi = 3.14159265358979;
            const double r = 6.0, ox = -0.25, oy = 0.28;
            const double a1 = 330.0;
            setColor(ren, WHITE);
            glyphStrokeArc(ren, cx, cy, size, ox, oy, r, 20.0, a1);
            const double ae = a1 * kPi / 180.0;
            const double px = ox + std::cos(ae) * r;
            const double py = oy + std::sin(ae) * r;
            const double tx = -std::sin(ae), ty = std::cos(ae);
            const double nx = std::cos(ae), ny = std::sin(ae);
            const double len = 4.4, rot = 45.0 * kPi / 180.0;
            const double back = len * std::cos(rot), side = len * std::sin(rot);
            for (int s = -1; s <= 1; s += 2)
                glyphStrokeLine(ren, cx, cy, size, px, py,
                                px - tx * back + s * nx * side,
                                py - ty * back + s * ny * side);
        } else if (glyph == GLYPH_FOLDER) {
            boxf(-8.0, -7.4, 8.2, 5.6, 2.0);
            boxf(-8.0, -4.9, 16.0, 12.3, 2.4);
            cutf(-5.8, -2.4, 11.6, 7.3, 1.4);
        } else if (glyph == GLYPH_FILE_IMAGE) {
            boxf(-8.0, -8.0, 16.0, 16.0, 3.0);
            cutDisc(4.4, -3.8, 2.0);
            cutPoly({{-6.0, 5.6}, {-2.6, -1.8}, {0.2, 2.0},
                     {2.0, 0.2}, {6.0, 5.6}});
        } else if (glyph == GLYPH_FILE_VIDEO) {
            boxf(-8.0, -8.0, 16.0, 16.0, 3.0);
            cutPoly({{-3.0, -5.0}, {-3.0, 5.0}, {5.2, 0.0}});
        } else if (glyph == GLYPH_FILE_AUDIO) {
            boxf(-8.0, -8.0, 16.0, 16.0, 3.0);
            cutDisc(-4.2, 3.4, 1.95);
            cutDisc(2.8, 2.2, 1.95);
            cutLine(-3.05, 3.2, -3.05, -3.2);
            cutLine(3.95, 2.0, 3.95, -4.3);
            cutLine(-3.05, -3.2, 3.95, -4.3);
        } else if (glyph == GLYPH_FILE_ARCHIVE) {
            boxf(-8.0, -8.0, 16.0, 16.0, 3.0);
            cutf(-0.9, -6.2, 1.8, 12.4, 0.6);
            cutf(-3.4, -5.0, 3.9, 2.4, 0.6);
            cutf(-0.5, -1.2, 3.9, 2.4, 0.6);
            cutf(-3.4, 2.6, 3.9, 2.4, 0.6);
        } else if (glyph == GLYPH_FILE_DOC) {
            boxf(-8.0, -8.0, 16.0, 16.0, 3.0);
            cutf(-4.8, -5.4, 9.6, 2.4, 1.2);
            cutf(-4.8, -1.2, 9.6, 2.4, 1.2);
            cutf(-4.8, 3.0, 6.0, 2.4, 1.2);
        } else if (glyph == GLYPH_FILE_CODE) {
            boxf(-8.0, -8.0, 16.0, 16.0, 3.0);
            cutLine(-1.8, -4.7, -5.6, 0.0);
            cutLine(-5.6, 0.0, -1.8, 4.7);
            cutLine(1.8, -4.7, 5.6, 0.0);
            cutLine(5.6, 0.0, 1.8, 4.7);
        } else if (glyph == GLYPH_FILE_EXE) {
            boxf(-8.0, -8.0, 16.0, 16.0, 3.0);
            cutf(-6.5, -4.6, 13.0, 2.4, 1.0);
            cutDisc(-5.8, -6.55, 0.95);
            cutDisc(-2.8, -6.55, 0.95);
            cutDisc(0.2, -6.55, 0.95);
        } else if (glyph == GLYPH_FILE_UNKNOWN) {
            boxf(-8.0, -8.0, 16.0, 16.0, 3.0);
            cutPoly({{2.0, -8.0}, {8.0, -8.0}, {8.0, -2.0}});
            cutLine(2.0, -7.2, 2.0, -2.2);
            cutLine(2.0, -2.2, 7.2, -2.2);
        } else {
            frame(-8, -8, 13, 13, 6);
            for (int i = 2; i <= 6; ++i) box(i, i, 3, 3);
        }
        break;
    }
    case GLYPH_MONITOR:    glyphMonitor(ren, cx, cy, size, WHITE); break;
    case GLYPH_SLIDERS:    glyphSliders(ren, cx, cy, size, WHITE); break;
    case GLYPH_SUN:        glyphSun(ren, cx, cy, size, WHITE); break;
    case GLYPH_MOON:       glyphMoon(ren, cx, cy, size, WHITE); break;
    case GLYPH_LOGO:       glyphLogo(ren, cx, cy, size, WHITE); break;
    default: break;
    }
}

/* 固定像素线宽的字形（滑杆、太阳、月亮、标志）必须按逻辑尺寸烘焙，
 * 否则下采样会把笔画缩成细线。设备缩放由线性插值完成。 */
static SDL_Texture *glyphMask(SDL_Renderer *ren, int glyph, int size, int &halfLog)
{
    const int hl = glyphHalf(size);
    halfLog = hl;
    long long key;
    if (SDL_Texture *hit = maskCacheGet(ren, MK_GLYPH, glyph, size, key)) return hit;

    const int n = 2 * hl + 1;
    /* 仅这组图标连线宽也按比例缩放，可先在高分辨率蒙版上绘制。 */
    const int ss = glyph >= GLYPH_HOME && glyph <= GLYPH_FILE_UNKNOWN ? MASK_SS : 1;
    SDL_Surface *cov = nullptr;
    {
        MaskCanvas cv(n * ss, n * ss);
        if (cv.ren) {
            g_baking = true;
            const int center = hl * ss + ss / 2;
            paintGlyph(cv.ren, glyph, center, center, size * ss);
            g_baking = false;
            cov = coverageFrom(cv.surf, n, n, ss);
        }
    }
    return maskCachePut(ren, key, cov, true);
}

static SDL_Texture *warnMask(SDL_Renderer *ren, int size, int &halfLog)
{
    const int hl = glyphHalf(size);
    halfLog = hl;
    long long key;
    if (SDL_Texture *hit = maskCacheGet(ren, MK_WARN, size, 0, key)) return hit;

    const int n = 2 * hl + 1;
    SDL_Surface *cov = nullptr;
    {
        MaskCanvas cv(n, n);
        if (cv.ren) {
            warningInk(cv.ren, hl, hl, size, 1);
            cov = coverageFrom(cv.surf, n, n, 1);
        }
    }
    return maskCachePut(ren, key, cov, true);
}

static void drawGlyph(SDL_Renderer *ren, int glyph, int cx, int cy, int size, SDL_Color c)
{
    if (glyph == GLYPH_NONE || size <= 0) return;
    ScaleScope scope(ren);
    int hl = 0;
    SDL_Texture *m = glyphMask(ren, glyph, size, hl);
    if (!m) return;
    const int hd = uiPx(hl);
    blitMask(ren, m, uiPx(cx) - hd, uiPx(cy) - hd, 2 * hd + 1, c);
}

static void glyphWarning(SDL_Renderer *ren, int cx, int cy, int size, SDL_Color c,
                         SDL_Color knockout)
{
    if (size <= 0) return;
    ScaleScope scope(ren);
    int hl = 0;
    SDL_Texture *m = warnMask(ren, size, hl);
    if (m) {
        const int hd = uiPx(hl);
        blitMask(ren, m, uiPx(cx) - hd, uiPx(cy) - hd, 2 * hd + 1, c);
    }
    /* The exclamation is two axis-aligned rects, so it needs no mask — but it
     * still has to be snapped to device pixels or its 3px bar lands on 3.75. */
    setColor(ren, knockout);
    SDL_Rect bar = uiDevRect(cx - 1, cy - size / 4, 3, size / 2);
    SDL_Rect dot = uiDevRect(cx - 1, cy + size / 3, 3, 3);
    SDL_RenderFillRect(ren, &bar);
    SDL_RenderFillRect(ren, &dot);
}

/* ── buttons ─────────────────────────────────────────────────────────────── */
static void drawButton(SDL_Renderer *ren, const Button &b)
{
    if (b.variant == BTN_V_GHOST) return;      /* hit area only, caller paints */

    const bool hot   = b.enabled && (g_hot == b.id);
    const bool press = b.enabled && (g_press == b.id);
    const int  r     = THEME.radius;
    TTF_Font *f = b.font ? b.font : g_fontBS;
    const int cx = b.rect.x + b.rect.w / 2;
    const int cy = b.rect.y + b.rect.h / 2;
    auto centred = [&](SDL_Color c) {
        if (b.glyph == GLYPH_NONE) {
            drawTextIn(ren, b.label, b.rect, c, f, ALIGN_CENTER);
            return;
        }
        const int size = (b.variant == BTN_V_MODE || b.rect.h <= 26) ? 16 : 18;
        int w = 0, h = 0;
        if (!b.label.empty()) TTF_SizeUTF8(f, b.label.c_str(), &w, &h);
        const int gx = b.label.empty() ? cx : cx - (uiCoord(w) + 8) / 2;
        drawGlyph(ren, b.glyph, gx, cy, size, c);
        drawTextV(ren, b.label, gx + size / 2 + 8, cy, c, f);
    };
    if (!b.enabled) {
        fillRoundRect(ren, b.rect, r, THEME.surfaceAlt);
        centred(withAlpha(THEME.textDim, 170));
        return;
    }
    switch (b.variant) {
    case BTN_V_NAV:
        if (b.on || hot || press)
            fillRoundRect(ren, b.rect, r, press ? THEME.press :
                          b.on ? THEME.primaryTint : THEME.surfaceAlt);
        centred(b.on ? THEME.onPrimaryTint : hot ? THEME.text : THEME.textDim);
        break;

    case BTN_V_CHOICE: {
        if (!b.framed) {
            /* 外观切换：选中态与轨道有独立边界。 */
            if (b.on)
                drawRoundRect(ren, b.rect, r - 2, press ? THEME.press : THEME.surface, THEME.accent);
            else if (hot || press)
                fillRoundRect(ren, b.rect, r - 2, press ? THEME.press : THEME.hover);
            centred(b.on ? THEME.accent : THEME.textDim);
        } else {
            const SDL_Color fill = b.on ? THEME.primaryTint : THEME.surface;
            drawRoundRect(ren, b.rect, r - 1, press ? THEME.press : fill,
                          b.on || hot ? THEME.accent : THEME.line);
            centred(b.on || hot ? THEME.accent : THEME.text);
        }
        break;
    }

    case BTN_V_MODE:
        fillRoundRect(ren, b.rect, r, press ? THEME.primaryHover :
                      hot ? THEME.primary : THEME.surfaceAlt);
        centred(hot || press ? THEME.onPrimary : THEME.text);
        break;

    case BTN_V_PRIMARY: {
        fillRoundRect(ren, b.rect, r,
                      (hot || press) ? THEME.primaryHover : THEME.primary);
        centred(THEME.onPrimary);
        break;
    }

    case BTN_V_DANGER:
        fillRoundRect(ren, b.rect, r, DANGER_SOLID);
        if (hot || press) fillRoundRect(ren, b.rect, r, withAlpha(BLACK, press ? 50 : 28));
        centred(WHITE);
        break;

    case BTN_V_LINK:
        if (hot || press) fillRoundRect(ren, b.rect, r, THEME.dangerTint);
        centred(hot || press ? THEME.onDangerTint : THEME.textDim);
        break;

    case BTN_V_SECONDARY:
    default:
        drawRoundRect(ren, b.rect, r, press ? THEME.press : THEME.surface,
                      hot || press ? THEME.accent : THEME.line);
        centred(hot || press ? THEME.accent : THEME.text);
        break;
    }
}

/* buildButtons() targets g_buttons; a detached file-transfer window builds its
 * own list. Every add* helper appends to whichever list is active. */
static std::vector<Button> *g_btn_target = &g_buttons;
static std::vector<Button> &buttonTarget()
{
    return g_btn_target ? *g_btn_target : g_buttons;
}

static void addButton(int x, int y, int w, int h, const std::string &label, int id,
                      int variant = BTN_V_SECONDARY, int glyph = GLYPH_NONE,
                      TTF_Font *font = nullptr, bool enabled = true)
{
    Button b;
    b.rect    = SDL_Rect{x, y, w, h};
    b.label   = label;
    b.id      = id;
    b.variant = variant;
    b.glyph   = glyph;
    b.font    = font;
    b.enabled = enabled;
    buttonTarget().push_back(b);
}

/** A selectable cell; 'on' fills it with the accent. Pass a glyph and leave
 * 'label' empty for an icon-only cell (the header appearance switcher). */
static void addChoice(int x, int y, int w, int h, const std::string &label,
                      int id, bool on, TTF_Font *font = nullptr,
                      int glyph = GLYPH_NONE)
{
    Button b;
    b.rect    = SDL_Rect{x, y, w, h};
    b.label   = label;
    b.id      = id;
    b.variant = BTN_V_CHOICE;
    b.glyph   = glyph;
    b.on      = on;
    b.font    = font;
    buttonTarget().push_back(b);
}

/** A cell of the header appearance switcher: a BTN_V_CHOICE that paints no
 * border of its own, because the track underneath already frames the three of
 * them (see the framed flag in drawButton). */
static void addSegment(int x, int y, int w, int h, int id, bool on, int glyph)
{
    addChoice(x, y, w, h, "", id, on, nullptr, glyph);
    buttonTarget().back().framed = false;
}

static void addNav(int y, const std::string &label, int id, int glyph, bool on)
{
    Button b;
    b.rect    = SDL_Rect{NAV_ITEM_X, y, NAV_ITEM_W, NAV_ITEM_H};
    b.label   = label;
    b.id      = id;
    b.variant = BTN_V_NAV;
    b.font    = on ? g_fontBS : g_font;
    b.glyph   = glyph;
    b.on      = on;
    buttonTarget().push_back(b);
}

static SDL_Color statusToneColor()
{
    switch (g_status_tone) {
    case StatusTone::Success: return THEME.success;
    case StatusTone::Warning: return THEME.warning;
    case StatusTone::Info:    return THEME.textDim;
    case StatusTone::Error:
    default:                  return THEME.danger;
    }
}

static std::string sendPhaseLabel()
{
    switch (g_send_phase) {
    case SP_CONNECTING: return "正在连接";
    case SP_PASSWORD:   return "需要连接密码";
    case SP_WAIT_AUTH:  return "等待对方授权";
    case SP_VERIFY:     return "正在验证密码";
    case SP_GRANTED:    return "对方已允许连接";
    case SP_LIVE:       return "正在" + g_child_label;
    case SP_FAILED:     return "连接失败";
    case SP_IDLE:
    default:            return "会话已结束";
    }
}

static SDL_Color sendPhaseColor()
{
    if (g_send_phase == SP_LIVE) return THEME.success;
    if (g_send_phase == SP_FAILED) return THEME.danger;
    if (g_send_phase == SP_PASSWORD || g_send_phase == SP_WAIT_AUTH ||
        g_send_phase == SP_VERIFY || g_send_phase == SP_GRANTED)
        return THEME.warning;
    if (g_send_phase == SP_IDLE) return THEME.textDim;
    return THEME.accent;
}

static std::string sendTargetName()
{
    return g_last_name.empty() ? g_last_ip : g_last_name;
}

static std::string sendTargetEndpoint()
{
    return g_last_ip + ":" +
           std::to_string(g_child_mode == SEND_STITCH ? KVM_PORT : g_last_port);
}

static void recordStartedSession()
{
    if (g_history_recorded || g_last_ip.empty()) return;
    g_history_recorded = true;
    historyUpsert(g_last_ip, g_last_port,
                  g_last_name.empty() ? g_last_ip : g_last_name,
                  sendModeKey(g_child_mode), g_last_dev_id);
    g_hist = historyLoad();
    g_hist_scroll = 0;
    /* 清空全部的范围随新记录变化，必须重新确认；单条删除保留确认框，由
     * BTN_HIST_CONFIRM 按稳定键重新定位目标行。 */
    if (g_history_confirm) {
        if (g_pending_remove.ip.empty()) {
            g_history_confirm = false;
        } else if (g_pending_remove.dev_id.empty() &&
                   !g_last_dev_id.empty() &&
                   g_pending_remove.ip == g_last_ip &&
                   g_pending_remove.port == g_last_port) {
            /* historyUpsert() 把同地址的无 dev_id 旧行吸收进刚写入的新行
             * 并补上 dev_id；把待删键提升为该行的稳定键。旧行仍在（例如
             * 写盘失败）时保持空 dev_id，由确认处理按地址匹配。 */
            bool legacy_kept = false;
            std::string adopted;
            for (const HistEntry &e : g_hist) {
                if (e.ip != g_pending_remove.ip ||
                    e.port != g_pending_remove.port)
                    continue;
                if (e.dev_id.empty()) {
                    legacy_kept = true;
                    break;
                }
                if (adopted.empty()) adopted = e.dev_id;
            }
            if (!legacy_kept) g_pending_remove.dev_id = adopted;
        }
    }
    if (g_press >= BTN_HIST_BASE && g_press <= BTN_HIST_CLEAR) g_press = BTN_NONE;
}

static bool validIPv4Address(const std::string &ip)
{
    if (ip.empty()) return false;
    int parts = 0;
    size_t begin = 0;
    while (begin < ip.size()) {
        const size_t end = ip.find('.', begin);
        if (end == begin) return false;
        int value = 0, digits = 0;
        for (size_t i = begin; i < end && i < ip.size(); i++) {
            const char c = ip[i];
            if (c < '0' || c > '9') return false;
            value = value * 10 + (c - '0');
            if (++digits > 3 || value > 255) return false;
        }
        if (digits == 0) return false;
        parts++;
        if (end == std::string::npos) return parts == 4;
        begin = end + 1;
    }
    return false;
}

/* ── format helpers ──────────────────────────────────────────────────────── */
static std::string relTime(long long ts)
{
    if (ts <= 0) return "未知";
    long long d = (long long)std::time(nullptr) - ts;
    if (d < 0) d = 0;
    if (d < 60) return "刚刚";
    if (d < 3600) return std::to_string(d / 60) + "分钟前";
    if (d < 86400) return std::to_string(d / 3600) + "小时前";
    if (d < 86400 * 30) return std::to_string(d / 86400) + "天前";
    return "很久以前";
}

/* ── update helpers ──────────────────────────────────────────────────────── */
static bool updateIsIgnored(const UpdateInfo &ui)
{
    return ui.state == UpdateState::Available && !g_cfg.ignored_version.empty() &&
           ui.remote_tag == g_cfg.ignored_version;
}

static bool homeHasNotice()
{
    const auto &ui = g_frame_update;
    return ui.state == UpdateState::Downloaded ||
           (ui.state == UpdateState::Available && !updateIsIgnored(ui));
}

/** True while the header update button has something to say: a release is
 * waiting (fresh, or stale from a failed refresh), being fetched, or on disk
 * ready to install. Ignored releases stay away. A failed check with no cached
 * release does NOT resurrect it; that lives in the 更新 card instead. */
static bool updateBadgeVisible(const UpdateInfo &ui)
{
    switch (ui.state) {
    case UpdateState::Available:   return !updateIsIgnored(ui);
    case UpdateState::Downloading:
    case UpdateState::Downloaded:  return true;
    default:                       return false;
    }
}

/* One line for the update row; 'col' receives the matching colour. */
static std::string updateStatusText(const UpdateInfo &ui, SDL_Color &col)
{
    switch (ui.state) {
    case UpdateState::Checking:
        col = THEME.textDim;
        return "正在检查更新…";
    case UpdateState::UpToDate:
        col = THEME.success;
        return "已是最新版本";
    case UpdateState::Available:
        if (ui.stale) {
            /* Refresh failed, but a previously verified newer release is
             * still offered. Keep that result visible; the buttons decide
             * whether it is installable. */
            col = THEME.warning;
            return "无法刷新：" + updateErrorText(ui.detail) +
                   "（上次发现新版本 " + ui.remote_tag + "）" +
                   (ui.from_manifest && !ui.installable
                        ? "（当前平台暂无安装包）" : "") +
                   (ui.required ? "（必须更新）" : "") +
                   (updateIsIgnored(ui) ? "·已忽略" : "");
        }
        if (!ui.installable) {
            col = THEME.warning;
            return "发现新版本 " + ui.remote_tag +
                   "（当前平台暂无安装包，请打开下载页）";
        }
        col = THEME.success;
        return "发现新版本 " + ui.remote_tag +
               (ui.source == "site" ? "（官网）"
                                    : (ui.source == "gitee" ? "（Gitee 镜像）" : "")) +
               (ui.required ? "（必须更新）" : "") +
               (updateIsIgnored(ui) ? "·已忽略" : "");
    case UpdateState::Downloading: {
        col = THEME.text;
        int p = updateProgress();
        const std::string head = (ui.source == "site")
                                     ? "正在从官网下载更新包…"
                                     : (ui.source == "gitee"
                                            ? "正在从 Gitee 镜像下载更新包…"
                                            : "正在下载更新包…");
        return (p >= 0) ? (head + " " + std::to_string(p) + "%") : head;
    }
    case UpdateState::Downloaded:
        if (!ui.detail.empty()) {            /* the last hand-over failed */
            col = THEME.danger;
            return updateErrorText(ui.detail);
        }
        col = THEME.success;
        return "更新包已下载";
    case UpdateState::Failed:
        if (ui.detail == "manifest_unverified") {
            col = THEME.danger;
            return "发现新版本 " + ui.remote_tag +
                   "，但无法验证更新信息（请打开下载页）";
        }
        /* A failed refresh must not hide what the last successful check knew:
         * say 「无法刷新」 and show the cached result, keeping the retry and
         * download-page buttons. Only a check with no cache is a failure. */
        if (!ui.is_download && g_cfg.last_update_ok > 0) {
            col = THEME.warning;
            std::string s = "无法刷新：" + updateErrorText(ui.detail);
            if (!g_cfg.last_update_remote.empty() &&
                updateVersionGreater(g_cfg.last_update_remote, MIVARA_VERSION))
                s += "（上次发现新版本 " + g_cfg.last_update_remote +
                     (g_cfg.ignored_version == g_cfg.last_update_remote
                          ? "，已忽略" : "") + "）";
            else
                s += "（上次检查为最新）";
            return s;
        }
        col = THEME.danger;
        return (ui.is_download ? "下载失败：" : "检查失败：") + updateErrorText(ui.detail);
    case UpdateState::Idle:
    default: {
        col = THEME.textDim;
        std::string s = "当前版本 v" MIVARA_VERSION;
        if (g_cfg.last_update_check > 0)
            s += " · 上次检查：" + relTime(g_cfg.last_update_check);
        return s;
    }
    }
}

static std::string codecDisplay(const std::string &impl)
{
    if (impl.empty()) return "—";
    if (impl.find("h264") != std::string::npos ||
        impl.find("avc") != std::string::npos) return "H.264";
    if (impl.find("h265") != std::string::npos ||
        impl.find("hevc") != std::string::npos) return "H.265";
    if (impl.find("av1") != std::string::npos) return "AV1";
    if (impl.find("raw") != std::string::npos) return "原始";
    return impl;
}

static std::string fmtMbps(const std::string &kbps)
{
    if (kbps.empty()) return "—";
    double kb = std::atof(kbps.c_str());
    char buf[32];
    if (kb >= 1000.0) {
        std::snprintf(buf, sizeof(buf), "%.1f Mbps", kb / 1000.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%.0f kbps", kb);
    }
    return buf;
}

static std::string truncateUtf8(const std::string &s, size_t maxChars)
{
    size_t n = 0, i = 0;
    while (i < s.size() && n < maxChars) {
        unsigned char c = (unsigned char)s[i];
        size_t adv = 1;
        if (c >= 0xF0) adv = 4;
        else if (c >= 0xE0) adv = 3;
        else if (c >= 0xC0) adv = 2;
        i += adv;
        n++;
    }
    if (i < s.size()) return s.substr(0, i) + "…";
    return s;
}

/** Clip to a pixel width by dropping trailing chars (with ellipsis). */
static std::string fitText(const std::string &s, TTF_Font *font, int maxW)
{
    if (!font || s.empty() || maxW <= 0) return s;
    /* 'maxW' is a layout width; the font is rasterised at the display scale, so
     * every measurement below comes back in device pixels — compare like with
     * like or a scaled build clips text that fits. */
    const int limit = uiPx(maxW);
    int w = 0, h = 0;
    TTF_SizeUTF8(font, s.c_str(), &w, &h);
    if (w <= limit) return s;
    /* Shrink the plain string, measure "…" only for display. An earlier
     * version re-appended "…" to an already-ellipsized string each pass, so
     * t never shrank once it ended with "…" — an infinite loop (frozen GUI)
     * whenever a label needed more than one char of clipping. */
    std::string t = s;
    while (t.size() > 1) {
        size_t end = t.size() - 1;
        while (end > 0 && ((unsigned char)t[end] & 0xC0) == 0x80) --end;
        t.resize(end);
        std::string shown = t + "…";
        TTF_SizeUTF8(font, shown.c_str(), &w, &h);
        if (w <= limit) return shown;
    }
    return "…";
}

/* Editing variant of fitText: keep the END of a long single-line string
 * visible, because the caret is always at the end. fitText hides exactly the
 * part the user is editing on a long path. */
static std::string tailFitText(const std::string &s, TTF_Font *font, int maxW)
{
    if (!font || s.empty() || maxW <= 0) return s;
    const int limit = uiPx(maxW);
    int w = 0, h = 0;
    TTF_SizeUTF8(font, s.c_str(), &w, &h);
    if (w <= limit) return s;
    size_t start = 0;
    while (start < s.size()) {
        size_t next = start + 1;
        while (next < s.size() && ((unsigned char)s[next] & 0xC0) == 0x80)
            ++next;
        start = next;
        const std::string shown = "…" + s.substr(start);
        TTF_SizeUTF8(font, shown.c_str(), &w, &h);
        if (w <= limit) return shown;
    }
    return "…";
}

/* ── log ring + STAT parsing ─────────────────────────────────────────────── */
static std::string persistLogPath()
{
#ifdef _WIN32
    return configDir() + "\\app.log";
#else
    return configDir() + "/app.log";
#endif
}

/* A long-running instance appends every child line, so app.log had grown to
 * tens of MB. One rotation at start-up keeps the file bounded without losing
 * the last run (kept as app.log.1, one generation). */
static void rotateLogFileIfLarge()
{
    const std::string path = persistLogPath();
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return;
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fclose(f);
    if (size < 16 * 1024 * 1024) return;
    const std::string old = path + ".1";
#ifdef _WIN32
    MoveFileExA(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
#else
    std::rename(path.c_str(), old.c_str());
#endif
}

static std::string logStamp()
{
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    int ms = (int)(std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()).count() % 1000);
    std::tm tmv = {};
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d ",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                  tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ms);
    return buf;
}

/* Persistent child/GUI diagnostics: %LOCALAPPDATA%\Mivara\app.log. */
static void persistLogLine(const std::string &line)
{
#ifdef _WIN32
    CreateDirectoryA(configDir().c_str(), nullptr);
#else
    mkdir(configDir().c_str(), 0755);
#endif
    FILE *f = std::fopen(persistLogPath().c_str(), "ab");
    if (!f) return;
    std::string stamped = logStamp() + line;
    if (stamped.empty() || stamped.back() != '\n') stamped += "\n";
    std::fwrite(stamped.data(), 1, stamped.size(), f);
    std::fclose(f);
}

static void logPush(const std::string &line)
{
    std::lock_guard<std::mutex> lk(g_log_mtx);
    g_log_lines.push_back(line);
    while ((int)g_log_lines.size() > LOG_CAP) g_log_lines.pop_front();
    if (g_log_scroll > 0) g_log_scroll++;   /* keep the user's viewport */
    persistLogLine(line);
}

static void closeAuthAsk(long id);
static void openPasswordAsk(const std::string &error);
static void closePasswordAsk(bool cancel);
static void openNextPasswordAsk();
static void dismissSenderPasswordPrompt();
static void showFromTray();

/* Short, non-leaking description of a receiver error token. */
static std::string receiverErrorText(const std::string &msg)
{
    if (msg == "bind_failed")         return "端口 17081 被占用或被防火墙拦截";
    if (msg == "socket_init_failed")  return "网络初始化失败";
    if (msg == "auth_failed")         return "连接密码错误";
    if (msg == "auth_throttled")      return "密码错误次数过多，请稍后再试";
    if (msg == "auth_timeout")        return "授权超时，已自动拒绝";
    if (msg == "auth_denied")         return "已拒绝连接请求";
    if (msg == "auth_config")         return "连接密码记录无效，请在设置中重新设置";
    if (msg == "spawn_failed")        return "接收程序启动失败";
    if (msg == "not_installed")       return "找不到 receiver 程序，请重新安装或运行 make";
    if (msg == "start_timeout")       return "接收服务启动超时，请重试";
    if (msg == "receiver_exited")     return "接收服务意外退出，请重试";
    if (msg == "receiver_unresponsive") return "接收进程无响应，请重新开启接收";
    if (msg == "version_mismatch")    return "对方版本不兼容，请将两端更新到同一版本";
    if (msg.empty())                  return "接收服务出现异常";
    return msg;
}

/* Sender-side failure tokens → user-facing text. The sender reports stable
 * tokens on STAT|event=error, and the PRD requires the user to be able to tell
 * a wrong password from a refusal, a timeout, a busy peer or a version skew.
 * Unknown values are shown unchanged: kvm.cpp already emits Chinese text. */
static std::string senderErrorText(const std::string &msg)
{
    if (msg == "bad_password")    return "连接密码错误";
    if (msg == "auth_timeout")    return "对方未在 30 秒内确认，已自动拒绝";
    if (msg == "auth_denied")     return "对方拒绝了连接请求";
    if (msg == "peer_busy")       return "对方正在接收其他连接，请稍后再试";
    if (msg == "auth_config")     return "对方接收授权配置异常，请在对方设置中重新设置连接密码";
    if (msg == "version_mismatch") return "两端版本不一致，请将软件更新到同一版本";
    if (msg == "legacy_peer")     return "对方版本过旧，不支持连接授权，请更新两端";
    if (msg == "auth_failed")     return "授权过程中连接已断开";
    if (msg == "codec_rejected")  return "对方不支持所选编码，请更换编码方式";
    if (msg == "dims_rejected")   return "分辨率不被对方接受，请调整缩放";
    if (msg == "decoder_unavailable") return "对方解码器不可用，请更换编码方式";
    if (msg == "handshake_rejected")  return "对方拒绝了握手";
    if (msg == "connect_failed")      return "无法连接对方（接收服务未开启或网络不可达）";
    if (msg == "no_response")         return "对方未响应，请检查接收服务与网络连接";
    if (msg == "protocol_error")      return "连接协议异常，请确认两端使用同一版本";
    if (msg == "encode_failed")       return "画面编码失败，请尝试更换编码方式";
    if (msg == "send_failed")         return "网络连接中断";
    if (msg == "encoder_open_failed" || msg == "encoder_rebuild_failed")
        return "编码器初始化失败，请更换编码方式";
    if (msg == "capture_failed_or_display_changed")
        return "屏幕采集失败，或显示配置已改变";
    if (msg == "vdd_startup_failed")  return "虚拟显示器启动失败";
    if (msg == "vdd_lost")            return "虚拟显示器已断开";
    if (msg == "resize_notify_failed" || msg == "reconfig_notify_failed")
        return "通知对方调整参数失败";
    return msg;
}

/* Reason text for an auxiliary service error token (never a password). */
static std::string recvServiceErrorText(const std::string &err)
{
    if (err == "bind_failed")        return "端口占用或被拦截";
    if (err == "socket_init_failed") return "网络初始化失败";
    if (err == "unsupported")        return "当前平台不支持";
    return err;
}

/* "端口 17083（端口被占用…）、拼接 17084（…）"
 * 17081 is the primary listener and is represented by RSV_FAILED, not here.
 * state=na (e.g. 拼接 on POSIX) is "not applicable", not a problem. */
static std::string recvServicesIssue(const RecvServices &svc)
{
    struct Item { const char *label; const RecvServiceState *st; };
    const Item items[5] = {{"端口", &svc.ports},
                           {"拼接", &svc.kvm},
                           {"文件投放", &svc.drop},
                           {"文件传输", &svc.files},
                           {"剪切板", &svc.clip}};
    std::string out;
    for (const Item &it : items) {
        if (it.st->state != 1) continue;     /* only fail() is a problem */
        if (!out.empty()) out += "、";
        out += it.label;
        out += " " + std::to_string(it.st->port);
        const std::string why = recvServiceErrorText(it.st->err);
        if (!why.empty()) out += "（" + why + "）";
    }
    return out;
}

static std::string receiverPeerLabel(const LiveStats &s)
{
    if (s.dev.empty() || s.dev == s.ip) return s.ip;
    return s.ip.empty() ? s.dev : s.dev + " · " + s.ip;
}

static void applyReceiverStat(const LiveStats &s)
{
    if (s.event == "drop" || s.event == "files") {
        logPush("[" + s.event + "] state=" + s.state +
                (s.msg.empty() ? "" : " · " + s.msg));
        return;
    }
    if (s.event == "policy") {
        bool recovered = false;
        bool bad = false;
        {
            std::lock_guard<std::mutex> lk(g_recv_mtx);
            if (!s.mode.empty()) g_recv_policy = s.mode;
            bad = (s.mode == "password" && s.record == "bad");
            /* A usable record — or a non-password policy, which has no record
             * at all — resolves 授权配置无效. Nothing else may clear it. */
            if (g_recv_error == "auth_config" &&
                (s.record == "ok" ||
                 (!s.mode.empty() && s.mode != "password"))) {
                g_recv_error.clear();
                recovered = true;
            }
        }
        if (bad) {
            std::lock_guard<std::mutex> lk(g_recv_mtx);
            g_recv_error = "auth_config";
            /* An active session is real; the new policy only affects new
             * connections, so do not paint the session as failed. */
            if (g_recv_state.load() != RSV_STREAMING) g_recv_state = RSV_FAILED;
            return;
        }
        if (recovered && g_receiver.active) g_recv_state = RSV_WAITING;
        return;
    }
    if (s.event == "ready" || s.event == "waiting") {
        /* A corrupt password record leaves the service listening but rejects
         * every connection. A later ready/waiting must never paint that as
         * 等待连接 — only a policy line with record=ok clears it. */
        if (s.record == "bad" || s.state == "error") {
            std::lock_guard<std::mutex> lk(g_recv_mtx);
            g_recv_error = "auth_config";
            if (!s.policy.empty()) g_recv_policy = s.policy;
            if (g_recv_state.load() != RSV_STREAMING) g_recv_state = RSV_FAILED;
            if (g_hidden)
                trayNotify("接收服务异常", receiverErrorText("auth_config"));
            return;
        }
        {
            std::lock_guard<std::mutex> lk(g_recv_mtx);
            if (!s.policy.empty()) g_recv_policy = s.policy;
            if (g_recv_error == "auth_config") {
                if (g_recv_state.load() != RSV_STREAMING) g_recv_state = RSV_FAILED;
                return;                     /* sticky until record=ok */
            }
            g_recv_error.clear();
        }
        const int cur = g_recv_state.load();
        if (cur != RSV_STREAMING && cur != RSV_AUTH)
            g_recv_state = RSV_WAITING;
        return;
    }
    if (s.event == "auth") {
        if (s.state == "pending") {
            g_auth_ask.open = true;
            g_auth_ask.id = std::atol(s.id.c_str());
            g_auth_ask.dev = s.dev;
            g_auth_ask.ip = s.ip;
            g_auth_ask.req = s.req;
            g_auth_ask.deadline = SDL_GetTicks() + 30000;
            g_recv_state = RSV_AUTH;
            {
                std::lock_guard<std::mutex> lk(g_recv_mtx);
                g_recv_peer = receiverPeerLabel(s);
            }
            /* The prompt has a 30 s deadline, so a hidden window must come
             * back immediately — a balloon alone would not let the user answer
             * in time. */
            if (g_hidden) {
                showFromTray();
                trayNotify("有设备请求连接",
                           (s.dev.empty() ? s.ip : s.dev) +
                               (s.req == "files"
                                    ? " 请求浏览和传输文件，请在 30 秒内选择"
                                    : s.req == "stitch"
                                          ? " 请求拼接控制，请在 30 秒内选择"
                                          : " 请求投屏/扩展，请在 30 秒内选择"));
            }
        } else if (s.state == "done") {
            const long id = std::atol(s.id.c_str());
            /* Only the request that owns the visible prompt may return the
             * state to "waiting"; a late done for an older id must not clear
             * a prompt the user is still looking at. */
            const bool current = g_auth_ask.open && g_auth_ask.id == id;
            closeAuthAsk(id);
            if (current && g_receiver.active) g_recv_state = RSV_WAITING;
        }
        return;
    }
    if (s.event == "start") {
        g_recv_state = RSV_STREAMING;
        std::lock_guard<std::mutex> lk(g_recv_mtx);
        g_recv_peer = receiverPeerLabel(s);
        /* A corrupt record cannot produce a real session; keep the token. */
        if (g_recv_error != "auth_config") g_recv_error.clear();
        return;
    }
    if (s.event == "stop") {
        if (g_receiver.active) g_recv_state = RSV_WAITING;
        {
            std::lock_guard<std::mutex> lk(g_recv_mtx);
            g_recv_peer.clear();
        }
        return;
    }
    if (s.event == "svc") {
        int val;
        if (s.state == "ok")       val = 0;
        else if (s.state == "fail") val = 1;
        else if (s.state == "na")   val = 2;
        else return;
        std::lock_guard<std::mutex> lk(g_recv_mtx);
        RecvServiceState *dst = nullptr;
        if (s.svc == "ports") dst = &g_recv_services.ports;
        else if (s.svc == "kvm")   dst = &g_recv_services.kvm;
        else if (s.svc == "drop")  dst = &g_recv_services.drop;
        else if (s.svc == "files") dst = &g_recv_services.files;
        else if (s.svc == "clip")  dst = &g_recv_services.clip;
        if (!dst) return;
        dst->state = val;
        if (s.port > 0) dst->port = s.port;
        dst->err = s.err;
        logPush(std::string("[gui] 接收服务 ") + s.svc + "(" +
                std::to_string(dst->port) + "): " + s.state +
                (s.stage.empty() ? "" : " stage=" + s.stage) +
                (s.err.empty() ? "" : " err=" + s.err));
        return;
    }
    if (s.event == "error") {
        std::lock_guard<std::mutex> lk(g_recv_mtx);
        g_recv_error = s.msg;
        /* Per-connection failures leave the service listening; a bind/socket
         * failure or an unusable password record makes the service a real
         * 开启失败. auth_config may also arrive for a second peer while a
         * session is live — that session is still real. */
        const bool fatal = (s.msg == "bind_failed" ||
                            s.msg == "socket_init_failed" ||
                            s.msg == "auth_config");
        if (fatal) {
            if (!(s.msg == "auth_config" &&
                  g_recv_state.load() == RSV_STREAMING))
                g_recv_state = RSV_FAILED;
            /* Errors must stay discoverable while the window is hidden. */
            if (g_hidden) trayNotify("接收服务异常", receiverErrorText(s.msg));
        }
        return;
    }
}

static void parseStatLine(const std::string &line, bool from_receiver)
{
    /* STAT|k=v|k=v|… */
    LiveStats s;
    s.valid = true;
    std::string body = line.substr(5);
    size_t pos = 0;
    while (pos < body.size()) {
        size_t bar = body.find('|', pos);
        std::string tok = (bar == std::string::npos)
                              ? body.substr(pos)
                              : body.substr(pos, bar - pos);
        size_t eq = tok.find('=');
        if (eq != std::string::npos) {
            std::string k = tok.substr(0, eq);
            std::string v = tok.substr(eq + 1);
            if (k == "t") s.t = v;
            else if (k == "frames") s.frames = v;
            else if (k == "fps") s.fps = v;
            else if (k == "kbps") s.kbps = v;
            else if (k == "codec") s.codec = v;
            else if (k == "hw") s.hw = v;
            else if (k == "mode") s.mode = v;
            else if (k == "src") s.src = v;
            else if (k == "dst") s.dst = v;
            else if (k == "quality") s.quality = v;
            else if (k == "event") s.event = v;
            else if (k == "msg") s.msg = v;
            else if (k == "state") s.state = v;
            else if (k == "side") s.side = v;
            else if (k == "retry") s.retry = v;
            else if (k == "reason") s.reason = v;
            else if (k == "id") s.id = v;
            else if (k == "dev") s.dev = v;
            else if (k == "dev_id") s.dev_id = v;
            else if (k == "ip") s.ip = v;
            else if (k == "req") s.req = v;
            else if (k == "policy") s.policy = v;
            else if (k == "record") s.record = v;
            else if (k == "svc") s.svc = v;
            else if (k == "stage") s.stage = v;
            else if (k == "err") s.err = v;
            else if (k == "port") s.port = std::atoi(v.c_str());
        }
        if (bar == std::string::npos) break;
        pos = bar + 1;
    }
    if (from_receiver) {
        /* The receiver owns the home status bar; its stats never drive the
         * sender's stat panel. */
        applyReceiverStat(s);
        return;
    }
    /* Once the user asked to stop, a line that was already in the pipe must
     * not resurrect the session UI (a reconnecting/start line can arrive
     * after stopSender cleared the phase and the note). */
    if (g_sender_stop_requested) return;
    /* File-drop progress is informational and must not replace the live
     * session snapshot (a drop line carries no frames/codec fields). */
    if (s.event == "drop" || s.event == "files") {
        logPush("[" + s.event + "] state=" + s.state +
                (s.msg.empty() ? "" : " · " + s.msg));
        return;
    }
    /* Each reconnect attempt starts with kvmRunController's normal
     * state=waiting line. The user is not starting a session — they are
     * waiting for the old one to come back — so keep the panel in the
     * reconnecting state until a real local/remote line arrives. */
    if (g_stitch_reconnecting && s.event == "stitch" && s.state == "waiting")
        s.state = "reconnecting";
    {
        std::lock_guard<std::mutex> lk(g_stats_mtx);
        g_stats = s;
    }
    /* Sender authorization progress: the connect screen (and the password
     * modal) follow these lines. The phase — not the last STAT payload — is
     * what renderScreen() reads, so an out-of-order line cannot leave the UI
     * claiming an active session while a password is still being checked. */
    if (s.event == "auth") {
        if (s.state == "need_password") {
            setSendPhase(SP_PASSWORD);
            if (g_pw_ask.open && g_pw_file_transfer) {
                /* The file client owns the one modal; show the sender prompt
                 * as soon as that one closes. */
                g_pw_sender_pending = true;
                g_pw_sender_error.clear();
            } else {
                openPasswordAsk(std::string());
            }
        } else if (s.state == "authenticating") {
            dismissSenderPasswordPrompt();
            setSendPhase(SP_VERIFY);
            g_auth_wait_note = "正在验证连接密码…";
        } else if (s.state == "waiting") {
            dismissSenderPasswordPrompt();
            setSendPhase(SP_WAIT_AUTH);
            g_auth_wait_note = "已发送连接请求，等待对方授权（最多 30 秒）…";
        } else if (s.state == "granted") {
            g_pw_sender_pending = false;
            g_pw_sender_error.clear();
            setSendPhase(SP_GRANTED);
            g_auth_wait_note = "对方已允许连接";
        } else if (s.state == "cancelled") {
            /* The sender gave up; a prompt queued behind the file client must
             * not pop up later for a session that no longer exists. */
            g_pw_sender_pending = false;
            g_pw_sender_error.clear();
            dismissSenderPasswordPrompt();
            setSendPhase(SP_CONNECTING);
            g_auth_wait_note.clear();
        }
    } else if (s.event == "error") {
        if (g_stitch_reconnecting && g_sender.active) {
            /* A reconnect attempt failed. The wrapper emits state=reconnecting
             * and tries again, and a genuinely terminal error is surfaced by
             * childExited(); flashing SP_FAILED here would hide the Stop
             * button and offer a Retry that is refused while the child lives. */
            return;
        }
        g_pw_sender_pending = false;
        g_pw_sender_error.clear();
        if (g_pw_ask.open && !g_pw_file_transfer) closePasswordAsk(false);
        if (!(g_sender_stop_requested && s.msg == "send_failed")) {
            setSendPhase(SP_FAILED);
            g_status_tone = StatusTone::Error;
        }
        g_auth_wait_note.clear();
    } else if (s.event == "start") {
        /* A successful reconnect emits the normal start line; the outage is
         * over, so drop the warning note and return to the live session. */
        if (g_stitch_reconnecting) {
            g_stitch_reconnecting = false;
            if (g_status_note.rfind(kStitchReconnectNote, 0) == 0) {
                g_status_note.clear();
                g_status_tone = StatusTone::Info;
            }
        }
        if (!s.dev_id.empty()) g_last_dev_id = s.dev_id;
        if (g_child_mode == SEND_STITCH) stitchSideSyncOnStart(s);
        setSendPhase(SP_LIVE);
        recordStartedSession();
        g_auth_wait_note.clear();
    } else if (s.event == "stitch") {
        /* state=waiting is emitted before the 17084 connect and before the peer
         * authorizes, so it is not a live session yet. local/remote are; and
         * reconnecting keeps the home stitch card alive while the controller
         * retries in the background (it never asks the user to reconnect by
         * hand). */
        if (s.state == "reconnecting") {
            g_stitch_reconnecting = true;
            setSendPhase(SP_LIVE);
            if (!s.retry.empty() ||
                g_status_note.rfind(kStitchReconnectNote, 0) != 0) {
                g_status_note = kStitchReconnectNote;
                if (!s.retry.empty())
                    g_status_note += "（第 " + s.retry + " 次）";
                g_status_note += "…";
            }
            g_status_tone = StatusTone::Warning;
            g_auth_wait_note.clear();
        } else if (s.state == "local" || s.state == "remote") {
            if (g_stitch_reconnecting) {
                g_stitch_reconnecting = false;
                if (g_status_note.rfind(kStitchReconnectNote, 0) == 0) {
                    g_status_note.clear();
                    g_status_tone = StatusTone::Info;
                }
            }
            if (!s.dev_id.empty()) g_last_dev_id = s.dev_id;
            setSendPhase(SP_LIVE);
            recordStartedSession();
            g_auth_wait_note.clear();
        }
    } else if (s.event == "stop") {
        setSendPhase(SP_IDLE);
        g_auth_wait_note.clear();
    }
}

/* Reader-thread log suppression. A stitch controller that keeps retrying
 * emits the same handful of lines every retry interval for hours (and the
 * receiver's SSDP NOTIFY heartbeat is periodic by design), so persisting each
 * one grew app.log to tens of MB — one file open/close per line. An identical
 * line repeated within 60 s is logged once, and the NOTIFY heartbeat is not
 * logged at all. The GUI state machine still receives every line. */
static bool childLineRecentlyLogged(const std::string &line)
{
    using Clock = std::chrono::steady_clock;
    struct Seen { std::string line; Clock::time_point at; };
    static thread_local std::deque<Seen> recent;
    const Clock::time_point now = Clock::now();
    bool seen = false;
    for (auto it = recent.begin(); it != recent.end(); ) {
        if (now - it->at > std::chrono::seconds(60)) it = recent.erase(it);
        else {
            if (it->line == line) seen = true;
            ++it;
        }
    }
    if (!seen) {
        recent.push_back(Seen{line, now});
        if (recent.size() > 64) recent.pop_front();
    }
    return seen;
}

static void handleChildLine(const std::string &line, bool from_receiver,
                            unsigned long epoch)
{
    static const char kNotifyPrefix[] = "SSDP: NOTIFY";
    if (line.compare(0, sizeof(kNotifyPrefix) - 1, kNotifyPrefix) == 0)
        return;                       /* periodic heartbeat, not an event */
    const bool repeat = childLineRecentlyLogged(line);
    if (line.compare(0, 5, "STAT|") == 0) {
        /* Reader thread: queue it for the GUI thread. Only the GUI thread may
         * open dialogs or touch SDL (SDL_StartTextInput in particular). */
        {
            std::lock_guard<std::mutex> lk(g_stat_q_mtx);
            if (g_stat_q.size() > 512) g_stat_q.pop_front();
            g_stat_q.push_back(StatMsg{line, from_receiver, epoch});
        }
        if (!repeat) persistLogLine(line);
    } else if (!repeat) {
        logPush(line);
    }
}

/** Apply every queued STAT line. GUI thread only, once per frame.
 *  Receiver lines carry the generation that produced them: a stop/restart
 *  bumps g_recv_epoch, so a teardown ready/waiting/stop line from the previous
 *  process can never put the UI back into 等待连接. */
static bool drainChildStats()
{
    std::deque<StatMsg> batch;
    {
        std::lock_guard<std::mutex> lk(g_stat_q_mtx);
        batch.swap(g_stat_q);
    }
    if (batch.empty()) return false;
    const unsigned long epoch = g_recv_epoch.load();
    for (auto &p : batch) {
        if (p.from_receiver && p.epoch != epoch) continue;
        parseStatLine(p.line, p.from_receiver);
    }
    g_ui_dirty = true;
    return true;
}

static void stopReader(ChildProc &child)
{
    if (child.reader.joinable()) child.reader.join();
#ifdef _WIN32
    if (child.stdout_read) {
        CloseHandle(child.stdout_read);
        child.stdout_read = nullptr;
    }
    if (child.stdin_write) {
        CloseHandle(child.stdin_write);
        child.stdin_write = nullptr;
    }
#else
    if (child.stdout_fd >= 0) {
        close(child.stdout_fd);
        child.stdout_fd = -1;
    }
    if (child.stdin_fd >= 0) {
        close(child.stdin_fd);
        child.stdin_fd = -1;
    }
#endif
}

/* Write one SETP|… line to the child's stdin (runtime reconfigure). */
static bool sendToChild(ChildProc &child, const std::string &line)
{
    const std::string s = line + "\n";
#ifdef _WIN32
    if (!child.stdin_write) return false;
    DWORD n = 0;
    return WriteFile(child.stdin_write, s.data(), (DWORD)s.size(), &n, nullptr) &&
           n == s.size();
#else
    if (child.stdin_fd < 0) return false;
    /* A pipe writes partially for buffers > PIPE_BUF, so loop. EPIPE means the
     * child is gone: report failure instead of writing on — SIGPIPE is ignored
     * in main() so a dead child can never kill the GUI. */
    size_t sent = 0;
    while (sent < s.size()) {
        ssize_t n = write(child.stdin_fd, s.data() + sent, s.size() - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += (size_t)n;
    }
    return true;
#endif
}

/* ── authorization dialogs ───────────────────────────────────────────────── */
/* Receiver side: a peer asks to connect and the policy is 每次手动授权. The
 * dialog mirrors the receiver's own 30 s deadline; when it lapses the
 * receiver denies on its own, so the app only stops showing the prompt. */
static void closeAuthAsk(long id)
{
    if (!g_auth_ask.open) return;
    if (id >= 0 && g_auth_ask.id != id) return;   /* a newer request owns it */
    g_auth_ask.open = false;
}

static void answerAuthAsk(bool allow)
{
    if (!g_auth_ask.open) return;
    const bool ok = sendToChild(g_receiver,
                                "AUTH|id=" + std::to_string(g_auth_ask.id) + "|" +
                                    (allow ? "allow" : "deny"));
    g_auth_ask.open = false;
    if (!ok) {
        /* The decision never reached the receiver. Report the real reason
         * instead of leaving the user believing the peer was answered. */
        if (childExited(g_receiver, "receiver")) {
            drainChildStats();
            std::lock_guard<std::mutex> lk(g_recv_mtx);
            g_recv_peer.clear();
            if (g_recv_error.empty()) g_recv_error = "receiver_exited";
            g_recv_state = RSV_FAILED;
            logPush("[gui] 授权答复失败：接收进程已退出");
        } else {
            std::lock_guard<std::mutex> lk(g_recv_mtx);
            g_recv_error = "receiver_unresponsive";
            g_recv_state = RSV_FAILED;
            logPush("[gui] 授权答复失败：接收进程无响应");
        }
        return;
    }
    if (g_receiver.active) g_recv_state = RSV_WAITING;
}

/* Text input is application-global. Closing one owner must not silently turn
 * it off for a field that still needs it. */
static void stopPasswordTextInput()
{
    SDL_StopTextInput();
    if (g_file_edit_side >= 0 || g_set_pw.open || g_screen == SCR_MANUAL_IP)
        SDL_StartTextInput();
}

/* Sender side: the receiver's policy is 仅允许密码连接. The password is typed
 * here, sent over stdin (never argv), and cleared as soon as it is handed
 * over. */
static void openPasswordAsk(const std::string &error)
{
    if (g_pw_ask.open) {
        if (!error.empty()) g_pw_ask.error = error;
        return;
    }
    g_pw_ask.open = true;
    g_pw_ask.show = false;
    g_pw_ask.text.clear();
    g_pw_ask.error = error;
    g_pw_ask.deadline = SDL_GetTicks() + 120000;
    SDL_StartTextInput();
    /* A password prompt is time-limited and must be answerable: a hidden
     * window cannot accept text, and a balloon alone would let the 120 s
     * deadline expire unanswered. */
    if (g_hidden) {
        showFromTray();
        trayNotify("对方要求输入连接密码",
                   "请输入该接收端设置的 4～8 个字符连接密码（字母不区分大小写）；120 秒内未输入将取消连接");
    }
}

static void offerPendingFilePassword()
{
    if (!g_file_open || g_file_state != FT_CLIENT_NEED_PASSWORD) return;
    if (g_pw_ask.open) {
        /* A sender password prompt owns the modal; wait for it to close. The
         * previous code simply dropped the file request and let the client
         * time out after 120 s. */
        g_file_pw_pending = true;
        return;
    }
    g_file_pw_pending = false;
    g_pw_file_transfer = true;
    openPasswordAsk("");
    /* The prompt lives in the main window; when the page is detached, move
     * input focus there (after openPasswordAsk may have restored a hidden
     * main window) so keystrokes reach the password field. */
    if (g_file_detached && g_file_win) {
        SDL_RestoreWindow(g_win);
        SDL_RaiseWindow(g_win);
        SDL_SetWindowInputFocus(g_win);
    }
}

/* The single modal is shared by the sender and the file client. Open whichever
 * request is still waiting after the previous owner closes it. */
static void openNextPasswordAsk()
{
    if (g_pw_ask.open) return;
    if (g_file_pw_pending && g_file_open &&
        g_file_state == FT_CLIENT_NEED_PASSWORD) {
        offerPendingFilePassword();
        return;
    }
    g_file_pw_pending = false;
    if (g_pw_sender_pending) {
        g_pw_sender_pending = false;
        g_pw_file_transfer = false;
        const std::string error = g_pw_sender_error;
        g_pw_sender_error.clear();
        openPasswordAsk(error);
    }
}

/* A sender STAT line must never close a prompt that belongs to the file
 * client. When the sender still owns it, release the modal and hand it to any
 * waiting file request. */
static void dismissSenderPasswordPrompt()
{
    if (!g_pw_ask.open || g_pw_file_transfer) return;
    g_pw_ask.open = false;
    g_pw_ask.text.assign(g_pw_ask.text.size(), '\0');
    g_pw_ask.text.clear();
    stopPasswordTextInput();
    openNextPasswordAsk();
}

static void closePasswordAsk(bool cancel)
{
    if (!g_pw_ask.open) return;
    const bool was_open = g_pw_ask.open;
    const bool for_files = g_pw_file_transfer;
    g_pw_ask.open = false;
    g_pw_file_transfer = false;
    g_pw_ask.text.assign(g_pw_ask.text.size(), '\0');
    g_pw_ask.text.clear();
    stopPasswordTextInput();
    if (cancel && was_open) {
        if (for_files) {
            ftClientPassword("");
            g_file_message = "已取消密码输入";
        } else {
            sendToChild(g_sender, "AUTH|cancel");
            setSendPhase(SP_CONNECTING);
            g_auth_wait_note.clear();
        }
    }
    if (for_files) g_file_pw_pending = false;
    openNextPasswordAsk();
}

static void submitPassword()
{
    if (!mivaraPasswordValid(g_pw_ask.text)) {
        g_pw_ask.error = mivaraPasswordRule();
        return;
    }
    const bool for_files = g_pw_file_transfer;
    if (for_files) ftClientPassword(g_pw_ask.text);
    else           sendToChild(g_sender, "AUTH|password=" + g_pw_ask.text);
    g_pw_ask.open = false;
    g_pw_file_transfer = false;
    g_pw_ask.text.assign(g_pw_ask.text.size(), '\0');
    g_pw_ask.text.clear();
    stopPasswordTextInput();
    if (for_files) {
        g_file_state = FT_CLIENT_VERIFYING;
        g_file_message = "正在验证连接密码…";
    } else {
        setSendPhase(SP_VERIFY);
        g_auth_wait_note = "正在验证连接密码…";
    }
    if (for_files) g_file_pw_pending = false;
    openNextPasswordAsk();
}

/* Single source of truth for the 4–8 character password field. A too-long
 * input is rejected as a whole and the original text is kept: the value that
 * is later saved/submitted must never be a silently truncated different
 * password. Non-ASCII / invisible bytes are rejected outright instead of
 * being dropped — with no confirmation field left, silently shrinking a
 * pasted password would save something the user never intended. */
static const int kPasswordMaxLen = 8;   /* mirrors the 4–8 rule in auth.h */

static bool appendPasswordInput(std::string &dst, const char *text,
                                std::string &err)
{
    std::string add;
    bool bad = false;
    if (text) {
        for (const char *c = text; *c; c++) {
            const unsigned char u = (unsigned char)*c;
            if (u >= 0x20 && u < 0x7F) add.push_back((char)u);
            else bad = true;
        }
    }
    if (bad) {
        err = "连接密码仅支持 ASCII 可见字符";
        return false;
    }
    if ((int)(dst.size() + add.size()) > kPasswordMaxLen) {
        err = "密码长度为 4～8 个字符";
        return false;
    }
    if (add.empty()) return false;      /* nothing visible: keep old text+err */
    dst += add;
    err.clear();
    return true;
}

/* Receiving-side password editor (设置 → 接收与安全). The plaintext lives only
 * in this field and is wiped on close; config.ini keeps salt + PBKDF2 hash
 * (see auth.h). The 显示密码 link replaces the old confirmation field. */
static void closeSetPwAsk()
{
    if (!g_set_pw.open) return;
    g_set_pw.open = false;
    g_set_pw.a.assign(g_set_pw.a.size(), '\0');
    g_set_pw.a.clear();
    g_set_pw.err.clear();
    SDL_StopTextInput();
}

static void openSetPwAsk()
{
    g_set_pw.open = true;
    g_set_pw.show = false;
    g_set_pw.a.clear();
    g_set_pw.err.clear();
    SDL_StartTextInput();
}

static void submitSetPassword()
{
    if (!mivaraPasswordValid(g_set_pw.a)) {
        g_set_pw.err = mivaraPasswordRule();
        return;
    }
    uint8_t salt[16], hash[32];
    uint32_t iter = (g_cfg_edit.auth_iter > 0)
                        ? (uint32_t)g_cfg_edit.auth_iter
                        : 0;
    if (!mivaraAuthMakeRecord(g_set_pw.a, salt, hash, iter)) {
        g_set_pw.err = "无法生成密码记录";
        return;
    }
    g_cfg_edit.auth_salt = mivaraHexEncode(salt, sizeof(salt));
    g_cfg_edit.auth_hash = mivaraHexEncode(hash, sizeof(hash));
    g_cfg_edit.auth_iter = (int)iter;
    closeSetPwAsk();
    g_status_note.clear();
    g_status_tone = StatusTone::Info;
}

/* Drop dialogs whose deadline the child owns (receiver: 30 s auto-deny,
 * sender: 120 s password prompt). */
static void tickAuthDialogs()
{
    const Uint32 now = SDL_GetTicks();
    if (g_auth_ask.open && (Sint32)(now - g_auth_ask.deadline) >= 0) {
        closeAuthAsk(-1);
        if (g_receiver.active && g_recv_state.load() == RSV_AUTH)
            g_recv_state = RSV_WAITING;
    }
    if (g_pw_ask.open && (Sint32)(now - g_pw_ask.deadline) >= 0)
        closePasswordAsk(true);
}

/* Diff the 7 transfer params into a SETP line; returns "SETP" if unchanged. */
static std::string buildSetpLine(const AppConfig &want, const AppConfig &have)
{
    std::string want_codec = (want.codec == "auto" || want.codec.empty())
                                 ? "h264" : want.codec;
    std::string have_codec = (have.codec == "auto" || have.codec.empty())
                                 ? "h264" : have.codec;
    std::string s = "SETP";
    auto add = [&](const char *k, const std::string &v) {
        s += "|"; s += k; s += "="; s += v;
    };
    if (want_codec != have_codec)                add("codec", want_codec);
    if ((want.hw_accel != 0) != (have.hw_accel != 0))
        add("hw", want.hw_accel ? "1" : "0");
    if (want.bitrate_kbps != have.bitrate_kbps)
        add("bitrate", std::to_string(want.bitrate_kbps));
    if (want.quality != have.quality)
        add("quality", std::to_string(want.quality));
    if (want.fps_limit != have.fps_limit)
        add("fps", std::to_string(want.fps_limit));
    if (want.scale_percent != have.scale_percent)
        add("scale", std::to_string(want.scale_percent));
    if (want.chroma != have.chroma)              add("chroma", want.chroma);
    return s;
}

static void applyMivaraWindowIcon(SDL_Window *window)
{
    SDL_Surface *icon = mivaraCreateIconSurface();
    if (!icon) return;
    SDL_SetWindowIcon(window, icon);
    SDL_FreeSurface(icon);
}

/* ── log window ──────────────────────────────────────────────────────────── */
static void openLogWindow()
{
    if (g_log_open) return;
    g_log_win = SDL_CreateWindow("Mivara 日志",
                                 SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                 uiPx(LOG_WIN_W), uiPx(LOG_WIN_H), 0);
    if (!g_log_win) return;
    applyMivaraWindowIcon(g_log_win);
    g_log_ren = SDL_CreateRenderer(g_log_win, -1,
                                   SDL_RENDERER_ACCELERATED |
                                       SDL_RENDERER_PRESENTVSYNC);
    if (!g_log_ren) {
        SDL_DestroyWindow(g_log_win);
        g_log_win = nullptr;
        return;
    }
    SDL_SetRenderDrawBlendMode(g_log_ren, SDL_BLENDMODE_BLEND);
    SDL_RenderSetScale(g_log_ren, g_uiScale, g_uiScale);   /* logical layout */
    g_log_open = true;
    g_log_scroll = 0;
}

static void closeLogWindow()
{
    if (!g_log_open) return;
    /* The log window owns its own renderer, so it owns its own shape masks —
     * an SDL_Texture may not outlive the renderer that made it. */
    dropMasks(g_log_ren);
    if (g_log_ren) SDL_DestroyRenderer(g_log_ren);
    if (g_log_win) SDL_DestroyWindow(g_log_win);
    g_log_ren = nullptr;
    g_log_win = nullptr;
    g_log_open = false;
}

static void toggleLogWindow()
{
    if (g_log_open) closeLogWindow();
    else openLogWindow();
}

static void renderLogWindow()
{
    if (!g_log_open || !g_log_ren) return;
    SDL_SetRenderDrawColor(g_log_ren, THEME.bg.r, THEME.bg.g, THEME.bg.b, 255);
    SDL_RenderClear(g_log_ren);

    /* toolbar */
    SDL_Rect bar{0, 0, LOG_WIN_W, 44};
    SDL_SetRenderDrawColor(g_log_ren, THEME.surface.r, THEME.surface.g,
                           THEME.surface.b, 255);
    SDL_RenderFillRect(g_log_ren, &bar);
    drawText(g_log_ren, "日志", 16, 10, THEME.text, g_font);

    SDL_Rect bClear{LOG_WIN_W - 150, 8, 64, 28};
    SDL_Rect bClose{LOG_WIN_W - 78, 8, 64, 28};
    int mx = -1, my = -1;
    if (SDL_GetMouseFocus() == g_log_win) {
        SDL_GetMouseState(&mx, &my);
        mx = uiCoord(mx);              /* device pixels -> logical layout */
        my = uiCoord(my);
    }
    auto hover = [&](const SDL_Rect &r) {
        return mx >= r.x && mx < r.x + r.w && my >= r.y && my < r.y + r.h;
    };
    SDL_Color c1 = hover(bClear) ? THEME.hover : THEME.surface;
    SDL_Color c2 = hover(bClose) ? THEME.hover : THEME.surface;
    drawRoundRect(g_log_ren, bClear, 6, c1, THEME.line);
    drawRoundRect(g_log_ren, bClose, 6, c2, THEME.line);
    drawText(g_log_ren, "清空", bClear.x + bClear.w / 2, bClear.y + 5,
             THEME.text, g_fontS, true);
    drawText(g_log_ren, "关闭", bClose.x + bClose.w / 2, bClose.y + 5,
             THEME.text, g_fontS, true);

    /* lines */
    std::vector<std::string> snap;
    {
        std::lock_guard<std::mutex> lk(g_log_mtx);
        snap.assign(g_log_lines.begin(), g_log_lines.end());
    }
    const int lineH = 20;
    const int top = 52;
    const int visible = (LOG_WIN_H - top - 8) / lineH;
    int total = (int)snap.size();
    if (g_log_scroll > total - visible) g_log_scroll = std::max(0, total - visible);
    if (g_log_scroll < 0) g_log_scroll = 0;
    int end = total - g_log_scroll;
    int start = std::max(0, end - visible);
    for (int i = start; i < end; i++) {
        int y = top + (i - start) * lineH;
        drawText(g_log_ren, snap[i], 10, y, THEME.textDim, g_fontS);
    }
    if (snap.empty())
        drawText(g_log_ren, "（暂无输出）", 16, top + 8, THEME.textDim, g_fontS);

    SDL_RenderPresent(g_log_ren);
}

static void handleLogClick(int x, int y)
{
    SDL_Rect bClear{LOG_WIN_W - 150, 8, 64, 28};
    SDL_Rect bClose{LOG_WIN_W - 78, 8, 64, 28};
    SDL_Point p{x, y};
    if (SDL_PointInRect(&p, &bClear)) {
        std::lock_guard<std::mutex> lk(g_log_mtx);
        g_log_lines.clear();
        g_log_scroll = 0;
    } else if (SDL_PointInRect(&p, &bClose)) {
        closeLogWindow();
    }
}

/* ── child process helpers ───────────────────────────────────────────────── */
static std::string sibling(const char *name)
{
    return exeDir() + "/" + name;
}

static bool spawnChild(ChildProc &child, const std::string &path,
                       const std::vector<std::string> &args,
                       unsigned spawn_flags, bool is_receiver = false,
                       unsigned long epoch = 0)
{
    if (child.active) return false;
    if (child.reader.joinable()) child.reader.join();

    /* Defence in depth: every receiver is launched with --gui and therefore
     * needs the stdin/stdout channel, whatever the caller passed. */
    if (is_receiver) spawn_flags |= SPAWN_PIPES;
    const bool pipes = (spawn_flags & SPAWN_PIPES) != 0;

#ifdef _WIN32
    const bool console = (spawn_flags & SPAWN_CONSOLE) != 0;
    std::string cmd = "\"" + path + "\"";
    for (auto &a : args) cmd += " " + a;
    std::vector<char> buf(cmd.begin(), cmd.end());
    buf.push_back('\0');

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    ZeroMemory(&child.pi, sizeof(child.pi));

    HANDLE hWrite = nullptr;
    HANDLE hInRead = nullptr;
    /* Console and pipe are independent: the console bit only chooses whether a
     * visible cmd window is allocated. CREATE_NO_WINDOW still allocates a
     * (hidden) console, so AttachConsole() in stopChild() keeps working either
     * way; with both bits set the child gets a visible console while its
     * stdout/stderr go to the pipe. */
    DWORD flags = console ? CREATE_NEW_CONSOLE : CREATE_NO_WINDOW;
    /* The child is stopped with a CTRL_BREAK aimed at its own process group
     * (see stopChild). Without this flag the child pid is not a group id, and
     * group 0 would also contain this GUI (it attaches to the child's console
     * to send the event) — a break delivered to the GUI started its own exit
     * and aborted it. Ctrl+C is disabled inside the new group; these children
     * are never stopped with CTRL_C (the stdin STOP line is primary). */
    flags |= CREATE_NEW_PROCESS_GROUP;
    if (pipes) {
        /* Anonymous pipes: stdout/stderr → reader thread, stdin ← AUTH/RX/SETP
         * lines. This is the channel the --gui receiver protocol depends on. */
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        if (!CreatePipe(&child.stdout_read, &hWrite, &sa, 0)) return false;
        SetHandleInformation(child.stdout_read, HANDLE_FLAG_INHERIT, 0);
        if (!CreatePipe(&hInRead, &child.stdin_write, &sa, 0)) {
            CloseHandle(hWrite);
            CloseHandle(child.stdout_read);
            child.stdout_read = nullptr;
            return false;
        }
        SetHandleInformation(child.stdin_write, HANDLE_FLAG_INHERIT, 0);
        si.dwFlags |= STARTF_USESTDHANDLES;
        si.hStdInput = hInRead;
        si.hStdOutput = hWrite;
        si.hStdError = hWrite;
    }

    BOOL ok = CreateProcessA(path.c_str(), buf.data(), nullptr, nullptr,
                             pipes ? TRUE : FALSE, flags,
                             nullptr, nullptr, &si, &child.pi);
    if (hWrite) CloseHandle(hWrite);        /* parent copy: EOF when child dies */
    if (hInRead) CloseHandle(hInRead);
    if (!ok) {
        if (child.stdout_read) {
            CloseHandle(child.stdout_read);
            child.stdout_read = nullptr;
        }
        if (child.stdin_write) {
            CloseHandle(child.stdin_write);
            child.stdin_write = nullptr;
        }
        return false;
    }
    child.active = true;
    if (pipes && child.stdout_read) {
        HANDLE hRead = child.stdout_read;
        child.reader = std::thread([hRead, is_receiver, epoch] {
            char chunk[4096];
            std::string partial;
            for (;;) {
                DWORD n = 0;
                BOOL rd = ReadFile(hRead, chunk, sizeof(chunk), &n, nullptr);
                if (!rd || n == 0) break;
                partial.append(chunk, n);
                size_t pos;
                while ((pos = partial.find('\n')) != std::string::npos) {
                    std::string line = partial.substr(0, pos);
                    partial.erase(0, pos + 1);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    handleChildLine(line, is_receiver, epoch);
                }
            }
            if (!partial.empty()) handleChildLine(partial, is_receiver, epoch);
        });
    }
    return true;
#else
    int fds[2] = {-1, -1};
    int in_fds[2] = {-1, -1};
    if (pipes) {
        if (pipe(fds) != 0) return false;
        if (pipe(in_fds) != 0) { close(fds[0]); close(fds[1]); return false; }
    }

    pid_t pid = fork();
    if (pid == 0) {
        if (pipes) {
            close(fds[0]);
            dup2(fds[1], 1);
            dup2(fds[1], 2);
            close(fds[1]);
            close(in_fds[1]);
            dup2(in_fds[0], 0);
            close(in_fds[0]);
        }
        std::vector<char *> argv;
        std::vector<std::string> store;
        store.push_back(path);
        for (auto &a : args) store.push_back(a);
        for (auto &s : store) argv.push_back(const_cast<char *>(s.c_str()));
        argv.push_back(nullptr);
        execv(path.c_str(), argv.data());
        _exit(127);
    }
    if (pid < 0) {
        if (pipes) {
            close(fds[0]); close(fds[1]);
            close(in_fds[0]); close(in_fds[1]);
        }
        return false;
    }
    if (pipes) {
        close(fds[1]);
        child.stdout_fd = fds[0];
        close(in_fds[0]);
        child.stdin_fd = in_fds[1];
        int fd = fds[0];
        child.reader = std::thread([fd, is_receiver, epoch] {
            char chunk[4096];
            std::string partial;
            for (;;) {
                ssize_t n = read(fd, chunk, sizeof(chunk));
                if (n <= 0) break;
                partial.append(chunk, (size_t)n);
                size_t pos;
                while ((pos = partial.find('\n')) != std::string::npos) {
                    std::string line = partial.substr(0, pos);
                    partial.erase(0, pos + 1);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    handleChildLine(line, is_receiver, epoch);
                }
            }
            if (!partial.empty()) handleChildLine(partial, is_receiver, epoch);
        });
    }
    child.pid = pid;
    child.active = true;
    return true;
#endif
}

#ifdef _WIN32
/* A NULL handler (SetConsoleCtrlHandler(nullptr, TRUE)) only swallows Ctrl+C,
 * not Ctrl+Break. The GUI attaches to the child's console before sending it a
 * break, so it keeps this handler installed as a belt-and-braces guard: the
 * break is aimed at the child's process group, but a console event already
 * queued on the shared console must never kill this process either. Everything
 * else stays default. */
static BOOL WINAPI stopIgnoreCtrlHandler(DWORD type)
{
    return (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) ? TRUE : FALSE;
}
#endif

/* Graceful stop: ask the child over its stdin pipe, falling back to a console
 * event, then to a hard kill. The pipe line (shared with the receiver) is the
 * primary path: on current Windows (verified on 11 26200) a GUI parent cannot
 * deliver Ctrl+C to a child console at all — GenerateConsoleCtrlEvent returns
 * success but no handler ever runs — so the old Ctrl+C-only sequence always
 * sat out the full 8 s timeout before TerminateProcess. Ctrl+Break *is*
 * delivered, and remains the fallback for the visible-status-console launch
 * (no stdin pipe) and for a child that ignored the pipe line; it is aimed at
 * the child's own process group, never console group 0 (see below). Either
 * way cleanup (stats flush, vddShutdown) still runs before the 8 s cap, and a
 * hard kill then force-detaches the virtual display so it can never linger
 * after a stop. */
static void stopChild(ChildProc &child, bool extend = false)
{
    if (!child.active) return;
#ifdef _WIN32
    bool hard_kill = false;
    bool exited = false;
    const DWORD deadline = GetTickCount() + 8000;

    /* 1) stdin command. The line is longer than the 8-character password
     * rule, so a child waiting at the interactive prompt cannot mistake it
     * for a password. */
    const bool asked = sendToChild(child, "STOP|mivara");
    if (asked)
        exited = WaitForSingleObject(child.pi.hProcess, 8000) == WAIT_OBJECT_0;

    /* 2) console fallback: no pipe (visible status console), or a child that
     * ignored the command. NEVER send to console group 0: this process has
     * just attached to the child's console, so group 0 also contains the GUI,
     * and a CTRL_BREAK delivered to the GUI starts its own exit. That exit
     * bypasses stopReader(), so the CRT teardown of the global ChildProc then
     * calls std::terminate on the still-joinable reader thread and aborts the
     * whole app (0x40000015). Children are spawned with
     * CREATE_NEW_PROCESS_GROUP, so the child pid is the group id to target
     * (CTRL_BREAK is the only event a process group accepts). A child that is
     * not a group leader (visible console, where Windows ignores the flag)
     * simply fails here and the hard kill below handles it. */
    if (!exited) {
        const DWORD left = deadline > GetTickCount()
                               ? deadline - GetTickCount() : 0;
        FreeConsole();
        SetConsoleCtrlHandler(stopIgnoreCtrlHandler, TRUE);
        if (AttachConsole(child.pi.dwProcessId)) {
            GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, child.pi.dwProcessId);
            /* Detach BEFORE waiting: when the child exits the visible console
             * is torn down and an attached process is terminated by the
             * resulting close event (verified — it survives only if this
             * FreeConsole happens first). */
            FreeConsole();
            exited = WaitForSingleObject(child.pi.hProcess, left) == WAIT_OBJECT_0;
        }
        SetConsoleCtrlHandler(stopIgnoreCtrlHandler, FALSE);
    }
    if (!exited) {
        TerminateProcess(child.pi.hProcess, 1);
        hard_kill = true;
    }
    CloseHandle(child.pi.hProcess);
    CloseHandle(child.pi.hThread);
    child.active = false;
    /* Safety net: a hard-killed extend sender never reached its own
     * vddShutdown() – detach the virtual display from here instead. */
    if (hard_kill && extend) {
        std::cout << "强制停止：正在移除虚拟显示器...\n";
        /* Resolve the same receiver record the sender was using so the
         * force-detach fallback never saves into another device's row. */
        vddSetPeer(g_last_dev_id, g_last_ip, g_last_port);
        if (vddForceDetach())
            std::cout << "虚拟显示器已移除\n";
        else
            std::cout << "虚拟显示器移除失败（可能本就未激活）\n";
    }
    stopReader(child);
#else
    kill(child.pid, SIGINT);
    for (int i = 0; i < 30; i++) {
        int st = 0;
        if (waitpid(child.pid, &st, WNOHANG) == child.pid) {
            child.active = false;
            stopReader(child);
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    kill(child.pid, SIGKILL);
    waitpid(child.pid, nullptr, 0);
    child.active = false;
    stopReader(child);
#endif
}

static bool childExited(ChildProc &child, const char *name)
{
    if (!child.active) return true;
#ifdef _WIN32
    if (WaitForSingleObject(child.pi.hProcess, 0) == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(child.pi.hProcess, &code);
        logPush(std::string("[gui] ") + name + " exited code=" +
                std::to_string((unsigned long)code));
        CloseHandle(child.pi.hProcess);
        CloseHandle(child.pi.hThread);
        child.active = false;
        stopReader(child);
        return true;
    }
    return false;
#else
    int st = 0;
    if (waitpid(child.pid, &st, WNOHANG) == child.pid) {
        logPush(std::string("[gui] ") + name + " exited");
        child.active = false;
        stopReader(child);
        return true;
    }
    return false;
#endif
}

/* A control line (AUTH reply, RX|reload) did not reach the receiver. Report
 * the real reason: a dead child and a live-but-stuck child are different
 * states and must not both look like "saved". */
static void noteReceiverControlFailure(const char *what)
{
    if (childExited(g_receiver, "receiver")) {
        drainChildStats();
        std::lock_guard<std::mutex> lk(g_recv_mtx);
        g_recv_peer.clear();
        if (g_recv_error.empty()) g_recv_error = "receiver_exited";
        g_recv_state = RSV_FAILED;
        g_status_note = "接收进程已退出，操作未生效";
        logPush(std::string("[gui] ") + what + "失败：接收进程已退出");
    } else {
        std::lock_guard<std::mutex> lk(g_recv_mtx);
        g_recv_error = "receiver_unresponsive";
        g_recv_state = RSV_FAILED;
        g_status_note = std::string(what) + "未生效：接收进程无响应";
        logPush(std::string("[gui] ") + what + "失败：接收进程无响应");
    }
}

/* Every sender stop path must also leave the connection phase: a dead child
 * must never keep the home screen showing 等待授权/会话进行中. */
static void stopSender()
{
    g_sender_stop_requested = true;
    cancelPendingProbe();
    stopChild(g_sender, g_child_extend);
    g_child_extend = false;
    g_send_phase = SP_IDLE;
    g_auth_wait_note.clear();
    g_sender_fail_reason.clear();
    if (g_stitch_reconnecting) {
        g_stitch_reconnecting = false;
        if (g_status_note.rfind(kStitchReconnectNote, 0) == 0)
            g_status_note.clear();
    }
    g_status_tone = StatusTone::Info;
    /* A queued sender password request is meaningless once the child is gone. */
    g_pw_sender_pending = false;
    g_pw_sender_error.clear();
    if (g_pw_ask.open && !g_pw_file_transfer) closePasswordAsk(false);
}

/* A receiver that never reports ready is not "正在开启" forever. Ten seconds
 * covers a cold start plus service-thread startup; the child is killed so a
 * retry can bind the ports. */
static void tickRecvState()
{
    if (g_recv_state.load() != RSV_STARTING || g_recv_started_at == 0) return;
    if (SDL_GetTicks() - g_recv_started_at <= 10000) return;
    ++g_recv_epoch;
    if (g_receiver.active) stopChild(g_receiver);
    closeAuthAsk(-1);
    {
        std::lock_guard<std::mutex> lk(g_recv_mtx);
        g_recv_peer.clear();
        g_recv_error = "start_timeout";
    }
    g_recv_started_at = 0;
    g_recv_state = RSV_FAILED;
    g_status_note = "启动接收超时，请重试";
    logPush("[gui] 启动接收超时（10 秒未就绪）");
}

static bool binaryExists(const std::string &p)
{
    FILE *f = fopen(p.c_str(), "rb");
    if (f) { fclose(f); return true; }
    return false;
}

#ifndef _WIN32
/* Name of an active wireless interface whose 802.11 power save is on, or
 * empty. A power-saving Wi-Fi peer can drop/delay incoming SYNs for seconds,
 * which looks like an unreachable receiver from another machine. `iw` is
 * optional: a missing tool or unknown output just skips the diagnostic. */
static std::string wifiPowerSaveOnInterface()
{
    DIR *d = opendir("/sys/class/net");
    if (!d) return {};
    std::vector<std::string> ifaces;
    while (struct dirent *e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        std::string p = std::string("/sys/class/net/") + e->d_name + "/wireless";
        struct stat st{};
        if (stat(p.c_str(), &st) == 0) ifaces.emplace_back(e->d_name);
    }
    closedir(d);
    const std::string iw = access("/usr/sbin/iw", X_OK) == 0 ? "/usr/sbin/iw"
                          : access("/sbin/iw", X_OK) == 0     ? "/sbin/iw"
                                                              : "iw";
    for (const auto &name : ifaces) {
        bool safe = !name.empty();
        for (char c : name) {
            if (!(std::isalnum((unsigned char)c) || c == '_' || c == '-' ||
                  c == '.' || c == ':')) {
                safe = false;
                break;
            }
        }
        if (!safe) continue;
        const std::string cmd = iw + " dev " + name + " get power_save 2>/dev/null";
        FILE *f = popen(cmd.c_str(), "r");
        if (!f) continue;
        char line[160];
        bool on = false;
        while (fgets(line, sizeof(line), f)) {
            if (std::strstr(line, "Power save: on")) {
                on = true;
                break;
            }
        }
        pclose(f);
        if (on) return name;
    }
    return {};
}
#endif

/* ── auto-start (Windows Task Scheduler) ─────────────────────────────────── */
#ifdef _WIN32
static std::wstring selfExePathW()
{
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return buf;
}

/* Fully-qualified System32 path for a system executable: CreateProcess with a
 * bare name searches the current directory first, so a planted schtasks.exe in
 * a user-writable working directory would run with this process's admin token. */
static std::wstring sysExePath(const wchar_t *name)
{
    wchar_t dir[MAX_PATH] = {0};
    if (!GetSystemDirectoryW(dir, MAX_PATH) || !dir[0])
        return std::wstring();   /* fail closed: never fall back to a bare name */
    return L"\"" + std::wstring(dir) + L"\\" + name + L"\"";
}

/* schtasks with CREATE_NO_WINDOW; waits for the exit code. */
static bool runHiddenW(const std::wstring &cmd)
{
    if (cmd.empty()) return false;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> line(cmd.begin(), cmd.end());
    line.push_back(L'\0');
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return false;
    WaitForSingleObject(pi.hProcess, 10000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return code == 0;
}
#endif

/* Task name must match the [UninstallRun] cleanup in installer/Mivara.iss. */
#ifdef _WIN32
static const wchar_t *kAutoStartTask = L"Mivara";

/* Does the logon task exist? schtasks exits non-zero when it does not, which
 * makes this the read-back used to verify a registration. */
static bool autoStartRegistered()
{
    return runHiddenW(sysExePath(L"schtasks.exe") + L" /query /tn \"" +
                      kAutoStartTask + L"\"");
}
#endif

/* Enable or disable the logon task, then return the state Task Scheduler
 * reports — never the requested one. A config flag that says "on" while the
 * task is absent would make the switch lie and launch nothing at logon. */
static bool applyAutoStart(int enable)
{
#ifdef _WIN32
    const std::wstring schtasks = sysExePath(L"schtasks.exe");
    if (enable) {
        /* /tr value must contain an embedded quoted path (spaces in
         * "Program Files"); /rl highest is what lets this requireAdministrator
         * app start at logon without a UAC prompt. */
        runHiddenW(schtasks + L" /create /tn \"" + kAutoStartTask +
                   L"\" /tr \"\\\"" + selfExePathW() +
                   L"\\\"\" /sc onlogon /rl highest /f");
    } else if (autoStartRegistered()) {
        /* Deleting an absent task exits non-zero; only ask when it is there. */
        runHiddenW(schtasks + L" /delete /tn \"" + kAutoStartTask + L"\" /f");
    }
    return autoStartRegistered();
#else
    (void)enable;
    return false;   /* auto-start is Windows-only */
#endif
}

/* Bring config.ini in line with what Task Scheduler actually holds. When the
 * preference is on, re-register on every start: this refreshes a moved exe
 * path and re-enables a task the user disabled by hand. When it is off, drop a
 * leftover task. A failure rewrites the config to the real state so the
 * settings switch never claims something logon will not do. */
static void reconcileAutoStart(AppConfig &cfg)
{
#ifdef _WIN32
    const bool want = (cfg.auto_start != 0);
    if (want) {
        if (!applyAutoStart(1)) {
            cfg.auto_start = 0;
            configSave(cfg);
            logPush("[gui] 开机自启动注册失败，已关闭该设置（计划任务不可写）");
        }
        return;
    }
    if (autoStartRegistered() && !applyAutoStart(0)) {
        cfg.auto_start = 1;
        configSave(cfg);
        logPush("[gui] 残留的开机自启动任务无法删除，已保持该设置为开");
    }
#else
    /* Auto-start is Windows-only: clear a preference stored by an older build
       or a copied config so the switch does not claim it works here. */
    if (cfg.auto_start != 0) {
        cfg.auto_start = 0;
        configSave(cfg);
    }
#endif
}

/* ── nav helpers ─────────────────────────────────────────────────────────── */
static NavTab navTabForScreen(Screen s)
{
    return (s == SCR_SETTINGS) ? NAV_SETTINGS : NAV_HOME;
}

/* Remember the last non-settings page for 取消 / ESC / 保存设置. */
static void setScreen(Screen s)
{
    g_screen = s;
    if (s != SCR_SETTINGS)
        g_session_screen = s;
}

static Screen resolveHomeScreen()
{
    /* 接收与发送状态都在主页；设置不能把用户送回已结束的搜索动画。 */
    if (g_sender.active) return SCR_HOME;
    if (g_session_screen == SCR_SEARCHING) {
        if (g_found_count > 0) return SCR_FOUND;
        if (!g_searching) return SCR_NOT_FOUND;
    }
    return g_session_screen;
}

/* ── actions ─────────────────────────────────────────────────────────────── */
static void cancelSearch()
{
    ++g_search_generation;
    g_search_cancel = true;
    g_searching = false;
}

static void startSearch()
{
    g_search_cancel = true;
    if (g_search_thread.joinable()) g_search_thread.join();
    g_search_cancel = false;
    g_status_note.clear();
    g_found_scroll = 0;
    g_searching = true;
    const unsigned long generation = ++g_search_generation;
    {
        std::lock_guard<std::mutex> lk(g_dev_mtx);
        g_devices.clear();
        g_search_updates.clear();
        g_found_count = 0;
    }
    g_search_thread = std::thread([generation] {
        DiscoveryOptions options;
        options.cancelled = &g_search_cancel;
        options.onDevice = [generation](const DiscoveredDevice &device) {
            std::lock_guard<std::mutex> lk(g_dev_mtx);
            g_search_updates.push_back({generation, device, false});
        };
        discoverReceivers(5, options);
        std::lock_guard<std::mutex> lk(g_dev_mtx);
        g_search_updates.push_back({generation, DiscoveredDevice("", 0), true});
    });
    setScreen(SCR_SEARCHING);
}

static void processSearchUpdates()
{
    std::vector<SearchUpdate> updates;
    {
        std::lock_guard<std::mutex> lk(g_dev_mtx);
        updates.swap(g_search_updates);
    }
    if (!updates.empty()) g_ui_dirty = true;
    for (const SearchUpdate &update : updates) {
        if (update.generation != g_search_generation.load()) continue;
        if (!update.finished) {
            {
                std::lock_guard<std::mutex> lk(g_dev_mtx);
                const bool duplicate = std::any_of(g_devices.begin(), g_devices.end(),
                    [&](const DiscoveredDevice &d) {
                        return d.ip_address == update.device.ip_address &&
                               d.tcp_port == update.device.tcp_port;
                    });
                if (!duplicate) g_devices.push_back(update.device);
                g_found_count = (int)g_devices.size();
            }
            if (g_screen == SCR_SEARCHING) setScreen(SCR_FOUND);
            continue;
        }
        g_searching = false;
        if (g_screen == SCR_SEARCHING)
            setScreen(g_found_count > 0 ? SCR_FOUND : SCR_NOT_FOUND);
    }
}

/* True when the live sender already targets this endpoint in this mode. The
 * UI uses it so clicking the current row is a no-op instead of a reconnect. */
static bool streamTargetIsCurrent(const std::string &ip, int port, int mode)
{
    if (!g_sender.active || mode != g_child_mode) return false;
    /* A failed child that has not been reaped yet must not swallow a retry. */
    if (g_send_phase == SP_FAILED) return false;
    if (ip != g_last_ip) return false;
    /* Stitch always dials KVM_PORT; the history port is irrelevant. */
    return mode == SEND_STITCH || port == g_last_port;
}

/* Own the target strings: history callers pass references into g_hist, and
 * recordStartedSession() reloads that vector when the session actually starts.
 * Returns true when a child was spawned or a background preflight probe was
 * started; the probe result is applied later by tickPendingProbe(). */
static bool launchStream(std::string ip, int port, int mode, std::string name,
                         std::string dev_id = std::string())
{
    /* A probe left over from an earlier click must not launch after this one. */
    cancelPendingProbe();
    /* One sender per process. A different target/mode is a deliberate switch:
     * stop the live child (bounded, graceful) and start the new session. */
    if (g_sender.active) {
        if (streamTargetIsCurrent(ip, port, mode)) {
            g_status_note = std::string("当前已在") + sendModeLabel(mode) +
                            "此设备";
            g_status_tone = StatusTone::Info;
            setScreen(SCR_HOME);
            return false;
        }
        logPush(std::string("[gui] switch ") + sendModeKey(g_child_mode) +
                " -> " + sendModeKey(mode) + " " + ip + ":" +
                std::to_string(port));
        stopSender();
    }
    const bool extend = (mode == SEND_EXTEND);
    const bool stitch = (mode == SEND_STITCH);
    g_child_extend = extend;
    g_child_mode = mode;
    g_child_label = sendModeLabel(mode);
    g_last_ip = ip;
    g_last_port = port;
    g_last_name = name;
    g_last_dev_id = dev_id;
    g_history_recorded = false;
    g_sender_stop_requested = false;
    g_stitch_reconnecting = false;
    g_send_phase = SP_CONNECTING;
    g_status_note.clear();
    g_status_tone = StatusTone::Info;
    g_auth_wait_note.clear();
    g_sender_fail_reason.clear();
    auto fail = [&](const std::string &message) {
        g_status_note = message;
        g_status_tone = StatusTone::Error;
        g_send_phase = SP_FAILED;
        g_sender_fail_reason = message;
        /* No session screen: the failed home card offers 重试 / 日志 / 关闭. */
        setScreen(SCR_HOME);
    };
    std::string path = sibling("sender.exe");
#ifndef _WIN32
    path = sibling("sender");
#endif
    if (!binaryExists(path)) {
        fail("找不到发送程序，请先运行 make");
        return false;
    }
    if (stitch && !kvmSupported()) {
        logPush("[gui] stitch is unavailable on this platform");
        fail("拼接模式目前仅支持 Windows");
        return false;
    }
    std::string codec = (g_cfg.codec == "auto" || g_cfg.codec.empty())
                            ? "h264" : g_cfg.codec;
    std::vector<std::string> args = {
        ip, std::to_string(port),
        "--mode", sendModeKey(mode),
        "--clipboard", g_cfg.clipboard_sync ? "1" : "0"
    };
    /* A stitch session has no capture/encoder: passing codec/quality flags
     * would only suggest they do something. */
    if (stitch) {
        /* Start on the side remembered for this peer (device id, then stored
         * address; config.ini is only the default for an unseen device). The
         * live card switches it afterwards with STITCH|side=… . */
        const int s = stitchSideForTarget(dev_id, ip, port);
        g_stitch_launch_side = s;
        args.push_back("--stitch-side");
        args.push_back(kStitchSideKey[s]);
        args.push_back("--file-drop");
        args.push_back(g_cfg.file_drop_send ? "1" : "0");
        args.push_back("--accept-files");
        args.push_back(g_cfg.file_drop_accept ? "1" : "0");
    } else {
        args.insert(args.end(), {
            "--codec", codec,
            "--hw", g_cfg.hw_accel ? "1" : "0",
            "--bitrate", std::to_string(g_cfg.bitrate_kbps),
            "--quality", std::to_string(g_cfg.quality),
            "--fps", std::to_string(g_cfg.fps_limit),
            "--scale", std::to_string(g_cfg.scale_percent),
            "--chroma", g_cfg.chroma
        });
        if (extend && !dev_id.empty()) {
            /* Let the sender resolve this receiver's remembered VDD
             * placement before the handshake (address fallback otherwise). */
            args.push_back("--peer-dev-id");
            args.push_back(dev_id);
        }
        if (extend && g_cfg.extend_res != "auto") {
            args.push_back("--extend-res");
            args.push_back(g_cfg.extend_res);
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_stats_mtx);
        g_stats = LiveStats{};
    }
    /* Drop any STAT lines the previous child queued before it was joined;
     * with g_sender_stop_requested reset below, they would otherwise be
     * applied to this new session. */
    {
        std::lock_guard<std::mutex> lk(g_stat_q_mtx);
        g_stat_q.clear();
    }
    logPush("[gui] launch sender " + ip + ":" + std::to_string(port) +
            " mode=" + sendModeKey(mode) + (stitch ? "" : " codec=" + codec));
#ifdef _WIN32
    /* Extend mode: the sender may append the receiver's exact resolution to
     * the virtual display driver's vdd_settings.xml. Enabled by default;
     * `vdd_mode_write=never` in config.ini opts out (legacy "ask" is treated
     * as always — the GUI no longer prompts). */
    if (extend) {
        const bool allow = g_cfg.vdd_mode_write != "never";
        args.push_back("--vdd-add-modes");
        args.push_back(allow ? "1" : "0");
        logPush(std::string("[gui] vdd_settings.xml write: ") +
                (allow ? "enabled" : "disabled by config"));
    }
#endif
    /* Sender keeps its old console semantics: 状态控制台 on = its own visible
     * console (no pipe), off = hidden child with the SETP/STAT pipes. */
    const unsigned spawn_flags =
        g_cfg.show_status_console ? SPAWN_CONSOLE : SPAWN_PIPES;
    /* The TCP preflight lives off the UI thread: a sleeping Wi-Fi peer can
     * need several seconds to answer, and failing after one 1.5 s attempt
     * used to report a healthy receiver as unreachable. */
    auto job = std::make_shared<ProbeJob>();
    job->kind = ProbeJobKind::Launch;
    job->ip = ip;
    job->probe_port = stitch ? KVM_PORT : port;
    job->path = path;
    job->args = std::move(args);
    job->spawn_flags = spawn_flags;
    job->stitch = stitch;
    startProbeJob(job);
    return true;
}

/* Apply a finished launch preflight on the main thread. A failed probe keeps
 * the reason (refused / timeout / unreachable) in the home failure card. */
static void finishLaunchProbe(const std::shared_ptr<ProbeJob> &job)
{
    if (job->status != TcpProbeStatus::Connected) {
        logPush("[gui] TCP probe failed for " + job->ip + ":" +
                std::to_string(job->probe_port) + " (" +
                tcpProbeStatusKey(job->status) + ")");
        const std::string msg = tcpProbeFailureText(
            job->status, job->ip, job->probe_port, job->stitch);
        g_status_note = msg;
        g_status_tone = StatusTone::Error;
        g_send_phase = SP_FAILED;
        g_sender_fail_reason = msg;
        setScreen(SCR_HOME);
        if (g_hidden) trayNotify("无法开始会话", msg);
        g_ui_dirty = true;
        return;
    }
    if (!spawnChild(g_sender, job->path, job->args, job->spawn_flags)) {
        logPush("[gui] spawn sender failed");
        const std::string msg = "无法启动发送程序，请查看日志";
        g_status_note = msg;
        g_status_tone = StatusTone::Error;
        g_send_phase = SP_FAILED;
        g_sender_fail_reason = msg;
        setScreen(SCR_HOME);
        if (g_hidden) trayNotify("无法开始会话", msg);
        g_ui_dirty = true;
        return;
    }
    g_status_tone = StatusTone::Info;
    g_live_params = g_cfg;
    setScreen(SCR_HOME);
    g_ui_dirty = true;
}

/* Apply a finished manual-IP probe. The user may have edited the address or
 * left the page while it ran; only a still-current job reaches here. */
static void finishManualProbe(const std::shared_ptr<ProbeJob> &job)
{
    if (g_screen != SCR_MANUAL_IP) return;
    if (job->status != TcpProbeStatus::Connected) {
        logPush("[gui] TCP probe failed for " + job->ip + ":" +
                std::to_string(job->probe_port) + " (" +
                tcpProbeStatusKey(job->status) + ")");
        g_manual_field_error = false;
        g_status_note = tcpProbeFailureText(job->status, job->ip, 17081, false);
        g_status_tone = StatusTone::Error;
        g_ui_dirty = true;
        return;
    }
    /* 用户已选择手动地址，丢弃仍在队列中的这一轮搜索结果。 */
    cancelSearch();
    g_found_scroll = 0;
    {
        std::lock_guard<std::mutex> lk(g_dev_mtx);
        g_devices.clear();
        g_devices.emplace_back(job->ip, 17081);
    }
    SDL_StopTextInput();
    g_status_note.clear();
    g_status_tone = StatusTone::Info;
    setScreen(SCR_FOUND);
    g_ui_dirty = true;
}

static void tickPendingProbe()
{
    if (!g_probe_job || !g_probe_job->done.load(std::memory_order_acquire))
        return;
    auto job = g_probe_job;
    g_probe_job.reset();
    if (job->worker.joinable()) job->worker.join();
    if (job->generation != g_probe_generation) return;
    if (job->kind == ProbeJobKind::Launch)
        finishLaunchProbe(job);
    else if (job->kind == ProbeJobKind::ManualIp)
        finishManualProbe(job);
}

/* ── independent two-way file page ────────────────────────────────────────── */
/* The page is rendered either in the main window's body column or in a
 * detached window. Both paths use fileLayout()/fileCanvas(); only the renderer
 * and the button list differ. */
static void drawFilePage(SDL_Renderer *ren, const FileLayout &L, int hot,
                         int press, bool detached);
static void fileStopEdit(bool commit);
static void fileEndDrag();
static int &fileScroll(bool remote);
static bool settingsDirty();

static bool fileRemoteReady()
{
    return g_file_open && g_file_state == FT_CLIENT_READY;
}

static const FtListing &fileListing(bool remote)
{
    return remote ? g_file_remote : g_file_local;
}

/* Entry indices actually visible in a pane (hidden files filtered). */
static std::vector<int> fileVisibleIndices(bool remote)
{
    const FtListing &list = fileListing(remote);
    const bool show_hidden = remote ? g_file_remote_show_hidden
                                    : g_file_local_show_hidden;
    std::vector<int> out;
    out.reserve(list.entries.size());
    for (int i = 0; i < (int)list.entries.size(); ++i) {
        const FtEntry &e = list.entries[(size_t)i];
        if (!show_hidden && e.hidden) continue;
        out.push_back(i);
    }
    return out;
}

static int fileCurrentVisibleRows()
{
    return fileLayout(fileCanvas(g_file_detached)).file_visible;
}

static void fileClampPaneScrolls()
{
    const int rows = fileCurrentVisibleRows();
    const int max_local =
        std::max(0, (int)fileVisibleIndices(false).size() - rows);
    const int max_remote =
        std::max(0, (int)fileVisibleIndices(true).size() - rows);
    if (g_file_local_scroll > max_local) g_file_local_scroll = max_local;
    if (g_file_remote_scroll > max_remote) g_file_remote_scroll = max_remote;
    if (g_file_local_scroll < 0) g_file_local_scroll = 0;
    if (g_file_remote_scroll < 0) g_file_remote_scroll = 0;
}

static int fileMaxScroll(bool remote)
{
    const int count = (int)fileVisibleIndices(remote).size();
    return std::max(0, count - fileCurrentVisibleRows());
}

static int fileEntryAtSlot(bool remote, int slot, int scroll)
{
    const std::vector<int> idx = fileVisibleIndices(remote);
    const int pos = scroll + slot;
    if (pos < 0 || pos >= (int)idx.size()) return -1;
    return idx[(size_t)pos];
}

static void fileResetPane(bool remote)
{
    int &sel = remote ? g_file_remote_sel : g_file_local_sel;
    int &scroll = remote ? g_file_remote_scroll : g_file_local_scroll;
    std::set<std::string> &marks = remote ? g_file_remote_marks
                                          : g_file_local_marks;
    sel = -1;
    scroll = 0;
    marks.clear();
    /* Do not touch g_file_edit_* here: a background listing refresh must not
     * silently disarm the select-all state of an in-progress path edit. */
    /* A listing replacement invalidates the slot indices a pending press was
     * aimed at; do not let the matching release act on the new mapping. */
    g_press = BTN_NONE;
    g_file_press = BTN_NONE;
}

static void filePushHistory(bool remote, const std::string &path)
{
    std::vector<std::string> &hist = remote ? g_file_remote_hist
                                            : g_file_local_hist;
    if (path.empty() || (!hist.empty() && hist.back() == path)) return;
    hist.push_back(path);
    if (hist.size() > 64) hist.erase(hist.begin());
}

/* Load the local pane. push_history is false for refresh/back/home, where the
 * caller owns the history entry. preserve_view keeps the user's checks,
 * selection-by-name and scroll across a background refresh (the transfer
 * queue drain) instead of resetting the pane under their hands. */
static void fileLoadLocal(const std::string &path, bool push_history = true,
                          bool preserve_view = false)
{
    FtListing next;
    std::string error;
    if (!ftLocalList(path, next, error)) {
        g_file_message = error.empty() ? "无法读取本机目录" : error;
        return;
    }
    std::string sel_name;
    if (g_file_local_sel >= 0 &&
        g_file_local_sel < (int)g_file_local.entries.size())
        sel_name = g_file_local.entries[(size_t)g_file_local_sel].name;
    if (push_history && !g_file_local.path.empty() &&
        g_file_local.path != next.path)
        filePushHistory(false, g_file_local.path);
    g_file_local = std::move(next);
    if (!preserve_view) {
        fileResetPane(false);
        return;
    }
    g_file_local_sel = -1;
    if (!sel_name.empty()) {
        for (int i = 0; i < (int)g_file_local.entries.size(); ++i) {
            if (g_file_local.entries[(size_t)i].name == sel_name) {
                g_file_local_sel = i;
                break;
            }
        }
    }
    std::set<std::string> keep;
    for (const FtEntry &e : g_file_local.entries)
        if (g_file_local_marks.count(e.name)) keep.insert(e.name);
    g_file_local_marks.swap(keep);
    const int max_scroll = fileMaxScroll(false);
    if (g_file_local_scroll > max_scroll) g_file_local_scroll = max_scroll;
    if (g_file_local_scroll < 0) g_file_local_scroll = 0;
}

static void fileLocalHome()
{
    std::string home, error;
    g_file_local_hist.clear();
    if (ftLocalHome(home, error)) fileLoadLocal(home, false);
    else                          fileLoadLocal("", false);
}

static void fileLocalUp()
{
    fileLoadLocal(ftPathParent(g_file_local.path));
}

static void fileLocalBack()
{
    if (g_file_local_hist.empty()) return;
    const std::string path = g_file_local_hist.back();
    g_file_local_hist.pop_back();
    fileLoadLocal(path, false);
}

static void fileLocalRoots()
{
    fileLoadLocal("");
}

static void fileRemoteHome()
{
    if (!fileRemoteReady() || ftClientBusy()) return;
    g_file_remote_hist.clear();
    g_file_remote_push_pending = false;
    g_file_message = "正在读取对端主目录…";
    g_file_refresh_notice = false;
    if (!ftClientListHome())
        g_file_message = "目录请求未能发送，请重新连接";
}

static void fileRemoteList(const std::string &path, bool preserve_notice = false,
                           bool push_history = true)
{
    if (!fileRemoteReady() || ftClientBusy()) return;
    /* Push the old path only when the LIST actually succeeds; a rejected path
     * must not leave a bogus entry in the back history. */
    g_file_remote_push_pending =
        push_history && !g_file_remote.path.empty() && g_file_remote.path != path;
    g_file_refresh_notice = preserve_notice;
    if (!preserve_notice)
        g_file_message = path.empty() ? "正在读取对端位置…"
                                      : "正在读取对端目录…";
    if (!ftClientList(path)) {
        g_file_refresh_notice = false;
        g_file_message = "路径无效、过长，或连接已关闭";
    }
}

static void fileRemoteRefresh()
{
    if (!fileRemoteReady() || ftClientBusy()) return;
    if (g_file_remote.path.empty()) {
        if (!ftClientRoots())
            g_file_message = "路径无效、过长，或连接已关闭";
    } else {
        fileRemoteList(g_file_remote.path, false, false);
    }
}

static void fileRemoteUp()
{
    fileRemoteList(ftPathParent(g_file_remote.path));
}

static void fileRemoteBack()
{
    if (g_file_remote_hist.empty()) return;
    if (!fileRemoteReady() || ftClientBusy()) return;
    const std::string path = g_file_remote_hist.back();
    g_file_remote_hist.pop_back();
    fileRemoteList(path, false, false);
}

static void fileRemoteRoots()
{
    fileRemoteList("");
}

/* ── detached window ─────────────────────────────────────────────────────── */
static bool openFileWindow()
{
    if (g_file_win) return true;
    g_file_win = SDL_CreateWindow("文件传输 · Mivara", SDL_WINDOWPOS_CENTERED,
                                  SDL_WINDOWPOS_CENTERED, uiPx(CONTENT_W),
                                  uiPx(WIN_H), 0);
    if (!g_file_win) return false;
    applyMivaraWindowIcon(g_file_win);
    /* The main window's vsync paces the shared loop; a second vsynced
     * presenter here would serialise two D3D swaps per frame. */
    g_file_ren = SDL_CreateRenderer(g_file_win, -1,
                                    SDL_RENDERER_ACCELERATED);
    if (!g_file_ren) {
        SDL_DestroyWindow(g_file_win);
        g_file_win = nullptr;
        return false;
    }
    SDL_SetRenderDrawBlendMode(g_file_ren, SDL_BLENDMODE_BLEND);
    SDL_RenderSetScale(g_file_ren, g_uiScale, g_uiScale);
    g_file_hot = BTN_NONE;
    g_file_press = BTN_NONE;
    return true;
}

static void closeFileWindow()
{
    if (!g_file_ren && !g_file_win) return;
    /* A mask texture may not outlive the renderer that made it. */
    if (g_file_ren) dropMasks(g_file_ren);
    if (g_file_ren) SDL_DestroyRenderer(g_file_ren);
    if (g_file_win) SDL_DestroyWindow(g_file_win);
    g_file_ren = nullptr;
    g_file_win = nullptr;
    g_file_hot = BTN_NONE;
    g_file_press = BTN_NONE;
    g_file_buttons.clear();
}

static bool fileOpenDetached()
{
    if (!openFileWindow()) return false;
    g_file_detached = true;
    fileClampPaneScrolls();
    if (g_screen == SCR_FILES) setScreen(SCR_HOME);
    g_press = BTN_NONE;
    g_file_press = BTN_NONE;
    return true;
}

static void fileAttachToMain()
{
    /* Attaching replaces the main window's page; never do that underneath an
     * unsaved Settings card, where the pending edits would be silently lost. */
    if (g_screen == SCR_SETTINGS && settingsDirty()) {
        g_file_message = "设置尚未保存，请先保存或取消后再合回";
        return;
    }
    closeFileWindow();
    g_file_detached = false;
    fileClampPaneScrolls();
    setScreen(SCR_FILES);
    if (g_hidden) {
        showFromTray();
    } else {
        /* A minimized or occluded main window would otherwise hide the page
         * the user just asked to move back into. */
        SDL_RestoreWindow(g_win);
        SDL_RaiseWindow(g_win);
        SDL_SetWindowInputFocus(g_win);
    }
    g_press = BTN_NONE;
    g_file_press = BTN_NONE;
}

static void fileToggleDetached()
{
    if (g_file_detached) {
        fileAttachToMain();
    } else if (!fileOpenDetached()) {
        g_file_message = "无法创建独立窗口，已保留在主窗口";
    }
}

static void renderFileWindow()
{
    if (!g_file_detached || !g_file_win || !g_file_ren) return;
    const Uint32 flags = SDL_GetWindowFlags(g_file_win);
    if (flags & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)) return;
    setColor(g_file_ren, THEME.bg);
    SDL_RenderClear(g_file_ren);
    const FileLayout L = fileLayout(fileCanvas(true));
    /* drawButton() reads the shared hover/press globals; swap in the detached
     * window's state for this present only. */
    const int old_hot = g_hot;
    const int old_press = g_press;
    g_hot = g_file_hot;
    g_press = g_file_press;
    drawFilePage(g_file_ren, L, g_file_hot, g_file_press, true);
    for (const Button &b : g_file_buttons) drawButton(g_file_ren, b);
    g_hot = old_hot;
    g_press = old_press;
    SDL_RenderPresent(g_file_ren);
}

/* Wheel over the detached page: task list first, then whichever pane holds the
 * pointer. Coordinates are window-local logical units. */
static void fileScrollWheel(int dir, int mx, int my, bool detached)
{
    const FileLayout L = fileLayout(fileCanvas(detached));
    const SDL_Point p{mx, my};
    if (SDL_PointInRect(&p, &L.card)) {
        const int max_scroll =
            std::max(0, (int)g_file_tasks.size() - L.task_visible);
        g_file_task_scroll -= dir * 2;
        if (g_file_task_scroll < 0) g_file_task_scroll = 0;
        if (g_file_task_scroll > max_scroll) g_file_task_scroll = max_scroll;
        /* The hit rects still describe the pre-scroll frame; cancel a press
         * so a release in this event batch cannot remove the wrong task. */
        if (detached) g_file_press = BTN_NONE;
        else          g_press = BTN_NONE;
        return;
    }
    for (int side = 0; side < 2; ++side) {
        if (!SDL_PointInRect(&p, &L.panes[side])) continue;
        const bool remote = side != 0;
        int &scroll = fileScroll(remote);
        scroll -= dir * 3;
        if (scroll < 0) scroll = 0;
        const int max_scroll = fileMaxScroll(remote);
        if (scroll > max_scroll) scroll = max_scroll;
        if (detached) g_file_press = BTN_NONE;
        else          g_press = BTN_NONE;
        return;
    }
}

/* ── page lifecycle ──────────────────────────────────────────────────────── */
static void closeFileTransfer()
{
    if (g_file_drag != FILE_DRAG_NONE) fileEndDrag();
    fileStopEdit(false);
    g_file_pw_pending = false;
    if (g_pw_file_transfer && g_pw_ask.open) closePasswordAsk(false);
    ftClientStop();
    closeFileWindow();
    g_file_detached = false;
    g_file_open = false;
    if (g_screen == SCR_FILES) setScreen(SCR_HOME);
    if (g_session_screen == SCR_FILES) g_session_screen = SCR_HOME;
    g_file_state = FT_CLIENT_DISCONNECTED;
    g_file_refresh_notice = false;
    g_file_remote_push_pending = false;
    g_file_local = FtListing{};
    g_file_remote = FtListing{};
    fileResetPane(false);
    fileResetPane(true);
    g_file_local_hist.clear();
    g_file_remote_hist.clear();
    g_file_tasks.clear();
    g_file_task_active = -1;
    g_file_task_scroll = 0;
    g_file_queue_paused = false;
    g_file_done_count = 0;
    g_file_refresh_pending = false;
    g_file_remote_name.clear();
    g_file_message.clear();
    g_press = BTN_NONE;
}

static bool fileStartConnection()
{
    g_file_state = FT_CLIENT_CONNECTING;
    g_file_pw_pending = false;
    g_file_message = "正在连接 " + g_file_ip + ":" +
                     std::to_string(FILEXFER_PORT) + "…";
    g_file_remote = FtListing{};
    g_file_remote_hist.clear();
    g_file_remote_push_pending = false;
    fileResetPane(true);
    g_file_refresh_notice = false;
    fileStopEdit(false);
    /* ftClientStart clears the event deque: a completion from the previous
     * connection can no longer arrive. Retry the lost active item instead of
     * leaving the queue pinned to a dead index. */
    g_file_task_active = -1;
    for (FileTask &t : g_file_tasks) {
        if (t.state == FTS_ACTIVE) {
            t.state = FTS_QUEUED;
            t.bytes = 0;
            t.detail.clear();
        }
    }
    if (!ftClientStart(g_file_ip, FILEXFER_PORT)) {
        g_file_state = FT_CLIENT_ERROR;
        g_file_message = "无法启动文件传输连接（请确认对端 IP 地址有效）";
        return false;
    }
    return true;
}

static void openFileTransfer(const std::string &ip, const std::string &name)
{
    /* 再次选择同一设备的「文件」只唤起窗口，保留正在运行的队列。 */
    if (g_file_open && !g_file_ip.empty() && g_file_ip == ip) {
        if (g_file_detached && g_file_win) {
            SDL_RestoreWindow(g_file_win);
            SDL_RaiseWindow(g_file_win);
            SDL_SetWindowInputFocus(g_file_win);
        } else {
            setScreen(SCR_FILES);
        }
        return;
    }
    if (g_file_open) closeFileTransfer();
    else ftClientStop();             /* discard events from an earlier page */
    g_files_origin = g_screen == SCR_FOUND ? SCR_FOUND : SCR_HOME;
    g_file_open = true;
    g_file_ip = ip;
    g_file_name = name.empty() ? ip : name;
    g_file_remote_name = g_file_name;
    g_file_local_name = ftLocalDeviceName();
    g_file_local = FtListing{};
    g_file_remote = FtListing{};
    g_file_local_hist.clear();
    g_file_remote_hist.clear();
    g_file_tasks.clear();
    g_file_task_active = -1;
    g_file_task_scroll = 0;
    g_file_queue_paused = false;
    g_file_done_count = 0;
    g_file_pw_pending = false;
    g_file_message.clear();
    g_file_refresh_notice = false;
    g_file_refresh_pending = false;
    g_file_remote_push_pending = false;
    fileResetPane(false);
    fileResetPane(true);
    std::string home, error;
    if (ftLocalHome(home, error)) fileLoadLocal(home, false);
    else                          fileLoadLocal("", false);
    if (g_cfg.file_transfer_detach) {
        if (!fileOpenDetached()) {
            setScreen(SCR_FILES);
            g_file_message = "无法创建独立窗口，已嵌入主窗口";
        }
    } else {
        setScreen(SCR_FILES);
    }
    fileStartConnection();
}

static void reconnectFileTransfer()
{
    if (!g_file_open || g_file_ip.empty()) return;
    g_file_pw_pending = false;
    if (g_pw_file_transfer && g_pw_ask.open) closePasswordAsk(false);
    ftClientStop();
    g_file_queue_paused = false;
    fileStartConnection();
}

/* ── selection ───────────────────────────────────────────────────────────── */
static std::set<std::string> &fileMarks(bool remote)
{
    return remote ? g_file_remote_marks : g_file_local_marks;
}

static int &fileSel(bool remote)
{
    return remote ? g_file_remote_sel : g_file_local_sel;
}

static int &fileScroll(bool remote)
{
    return remote ? g_file_remote_scroll : g_file_local_scroll;
}

static std::vector<const FtEntry *> fileSelection(bool remote)
{
    const FtListing &list = fileListing(remote);
    std::set<std::string> &marks = fileMarks(remote);
    std::vector<const FtEntry *> out;
    if (!marks.empty()) {
        for (const FtEntry &e : list.entries)
            if (marks.count(e.name)) out.push_back(&e);
    } else {
        const int sel = fileSel(remote);
        if (sel >= 0 && sel < (int)list.entries.size())
            out.push_back(&list.entries[(size_t)sel]);
    }
    return out;
}

static int fileSideSelectedFiles(bool remote)
{
    const FtListing &list = fileListing(remote);
    const std::set<std::string> &marks = fileMarks(remote);
    int n = 0;
    if (!marks.empty()) {
        for (const FtEntry &e : list.entries)
            if (!e.directory && marks.count(e.name)) ++n;
    } else {
        const int sel = fileSel(remote);
        if (sel >= 0 && sel < (int)list.entries.size() &&
            !list.entries[(size_t)sel].directory)
            ++n;
    }
    return n;
}

static void fileToggleMark(bool remote, int slot)
{
    const int idx = fileEntryAtSlot(remote, slot, fileScroll(remote));
    if (idx < 0) return;
    const std::string &name = fileListing(remote).entries[(size_t)idx].name;
    std::set<std::string> &marks = fileMarks(remote);
    if (!marks.erase(name)) marks.insert(name);
}

static void fileToggleMarkAll(bool remote)
{
    const std::vector<int> idx = fileVisibleIndices(remote);
    std::set<std::string> &marks = fileMarks(remote);
    const FtListing &list = fileListing(remote);
    bool all = !idx.empty();
    for (int i : idx) {
        if (!marks.count(list.entries[(size_t)i].name)) {
            all = false;
            break;
        }
    }
    if (all) {
        marks.clear();
    } else {
        for (int i : idx) marks.insert(list.entries[(size_t)i].name);
    }
}

static void fileActivateRow(bool remote, int slot)
{
    const int idx = fileEntryAtSlot(remote, slot, fileScroll(remote));
    if (idx < 0) return;
    if (remote && (!fileRemoteReady() || ftClientBusy())) return;
    const FtListing &list = fileListing(remote);
    fileSel(remote) = idx;
    const FtEntry entry = list.entries[(size_t)idx]; /* stable across refresh */
    if (g_mouse_clicks < 2 || !entry.directory) return;
    const std::string path = ftPathJoin(list.path, entry.name);
    if (path.empty()) return;
    if (remote) fileRemoteList(path);
    else        fileLoadLocal(path);
}

/* ── transfer queue ──────────────────────────────────────────────────────── */
static bool fileQueueFull()
{
    return g_file_tasks.size() >= 200;
}

static bool fileEnqueue(bool remote, const FtEntry &e)
{
    if (fileQueueFull()) return false;
    FileTask t;
    t.upload = !remote;
    t.name = e.name;
    t.size = e.size;
    if (!remote) {
        t.source_dir = g_file_local.path;
        t.dest_dir = g_file_remote.path;
        t.source_path = ftPathJoin(g_file_local.path, e.name);
        t.dest_path = g_file_remote.path;
    } else {
        t.source_dir = g_file_remote.path;
        t.dest_dir = g_file_local.path;
        t.source_path = ftPathJoin(g_file_remote.path, e.name);
        t.dest_path = g_file_local.path;
    }
    if (t.source_path.empty() || t.dest_path.empty()) return false;
    g_file_tasks.push_back(std::move(t));
    return true;
}

static void fileRefreshAfterQueue()
{
    if (!g_file_open) return;
    if (fileRemoteReady() && !ftClientBusy())
        fileRemoteList(g_file_remote.path, true, false);
    fileLoadLocal(g_file_local.path, false, true);
}

static bool fileQueueAdvance()
{
    if (!g_file_open || g_file_queue_paused || g_file_task_active >= 0)
        return false;
    if (!fileRemoteReady() || ftClientBusy()) return false;
    for (int i = 0; i < (int)g_file_tasks.size(); ++i) {
        FileTask &t = g_file_tasks[(size_t)i];
        if (t.state != FTS_QUEUED) continue;
        t.state = FTS_ACTIVE;
        t.bytes = 0;
        t.detail.clear();
        g_file_task_active = i;
        const bool ok = t.upload
                            ? ftClientUpload(t.source_path, t.dest_path)
                            : ftClientDownload(t.source_path, t.dest_path);
        if (!ok) {
            /* Paths were validated at enqueue, so this is the client being
             * busy or already dead. Keep the item queued and pause instead of
             * failing the whole queue one item at a time. */
            t.state = FTS_QUEUED;
            t.bytes = 0;
            t.detail.clear();
            g_file_task_active = -1;
            g_file_queue_paused = true;
            g_file_message = "连接已断开，传输队列已暂停";
            return false;
        }
        g_file_message = (t.upload ? "正在发送 " : "正在接收 ") + t.name;
        return true;
    }
    return false;
}

/* Single scheduling point, called once per frame after the event drain. The
 * queue is never advanced from inside a completion event: a terminal download
 * cancel pushes COMPLETE and then DISCONNECTED in the same drain, and starting
 * the next item on the dead socket would mark it failed for no reason. */
static void filePump()
{
    if (!g_file_open) return;
    if (g_file_task_active < 0 && !g_file_queue_paused &&
        fileRemoteReady() && !ftClientBusy())
        fileQueueAdvance();
    if (g_file_refresh_pending && g_file_task_active < 0 &&
        !ftClientBusy()) {
        g_file_refresh_pending = false;
        fileRefreshAfterQueue();
    }
}

static void fileTaskComplete(const FtEvent &e)
{
    if (g_file_task_active < 0 ||
        g_file_task_active >= (int)g_file_tasks.size())
        return;
    /* The client serialises operations, so a non-mkdir COMPLETE while an item
     * is active always belongs to that item. Do not match on the name: a
     * successful download may report a final name chosen locally. */
    FileTask &t = g_file_tasks[(size_t)g_file_task_active];
    t.bytes = e.bytes;
    t.total = e.total;
    if (e.status == FT_OK) {
        t.state = FTS_DONE;
        t.detail = e.message;
        ++g_file_done_count;
        g_file_message = (t.upload ? "已发送：" : "已接收：") + t.name;
    } else if (e.status == FT_ERR_CANCELLED) {
        t.state = FTS_CANCELLED;
        t.detail = e.message.empty() ? "已取消" : e.message;
        g_file_message = t.name + "：已取消";
    } else {
        t.state = FTS_FAILED;
        t.detail = e.message.empty() ? ftStatusText(e.status) : e.message;
        g_file_message = t.name + "：" + t.detail;
    }
    g_file_task_active = -1;
    /* Refreshed by filePump once the queue is genuinely idle, not here: the
     * following STATE event may still invalidate the connection. */
    g_file_refresh_pending = true;
}

static void fileSendSelection(bool remote)
{
    if (!fileRemoteReady() || ftClientBusy()) return;
    if (remote ? g_file_local.path.empty() : g_file_remote.path.empty()) {
        g_file_message = "请先进入接收目录";
        return;
    }
    const std::vector<const FtEntry *> sel = fileSelection(remote);
    if (sel.empty()) {
        g_file_message = "请先选择要发送的文件";
        return;
    }
    int added = 0, dirs = 0, rejected = 0;
    for (const FtEntry *e : sel) {
        if (e->directory) {
            ++dirs;
            continue;
        }
        if (fileEnqueue(remote, *e)) ++added;
        else                        ++rejected;
    }
    if (!added) {
        g_file_message = dirs ? "暂不支持发送文件夹" : "无法加入传输队列";
        return;
    }
    std::string msg = "已加入传输列表：" + std::to_string(added) + " 个文件";
    if (dirs)     msg += "，跳过 " + std::to_string(dirs) + " 个文件夹";
    if (rejected) msg += "，" + std::to_string(rejected) + " 个无法排队";
    g_file_message = msg;
    fileMarks(remote).clear();
    g_file_queue_paused = false;
    fileQueueAdvance();
}

static void filePauseQueue()
{
    g_file_queue_paused = true;
    g_file_message = "传输队列已暂停；当前文件会继续完成";
}

static void fileResumeQueue()
{
    g_file_queue_paused = false;
    g_file_message = "继续传输";
    fileQueueAdvance();
}

static void fileCancelAll()
{
    bool queued = false;
    for (FileTask &t : g_file_tasks) {
        if (t.state == FTS_QUEUED) {
            t.state = FTS_CANCELLED;
            t.detail = "已取消";
            queued = true;
        }
    }
    if (g_file_task_active >= 0) {
        g_file_queue_paused = true;
        ftClientCancelOperation();
        g_file_message = "正在取消当前传输…";
    } else if (queued) {
        g_file_message = "已取消排队中的传输";
    }
}

static void fileClearFinished()
{
    std::vector<FileTask> keep;
    keep.reserve(g_file_tasks.size());
    int new_active = -1;
    for (int i = 0; i < (int)g_file_tasks.size(); ++i) {
        const FileTask &t = g_file_tasks[(size_t)i];
        if (i == g_file_task_active) {
            new_active = (int)keep.size();
            keep.push_back(t);
        } else if (t.state == FTS_QUEUED) {
            keep.push_back(t);
        }
    }
    g_file_tasks = std::move(keep);
    g_file_task_active = new_active;
    g_file_task_scroll = 0;
    g_file_message = "已清除完结任务";
}

static void fileRemoveTask(int slot)
{
    const int idx = g_file_task_scroll + slot;
    if (idx < 0 || idx >= (int)g_file_tasks.size()) return;
    const FileTask &t = g_file_tasks[(size_t)idx];
    if (idx == g_file_task_active) {
        g_file_queue_paused = true;
        ftClientCancelOperation();
        g_file_message = "正在取消当前传输…";
        return;
    }
    if (t.state == FTS_ACTIVE) return;
    g_file_tasks.erase(g_file_tasks.begin() + idx);
    if (g_file_task_active > idx) --g_file_task_active;
    const int max_scroll = std::max(0, (int)g_file_tasks.size() - 1);
    if (g_file_task_scroll > max_scroll) g_file_task_scroll = max_scroll;
}

static void fileLocateTask(int slot)
{
    const int idx = g_file_task_scroll + slot;
    if (idx < 0 || idx >= (int)g_file_tasks.size()) return;
    const FileTask &t = g_file_tasks[(size_t)idx];
    bool target_remote;
    std::string dir;
    if (t.state == FTS_DONE) {
        target_remote = t.upload;      /* destination: remote for upload */
        dir = t.dest_dir;
    } else {
        target_remote = !t.upload;     /* source: remote for download */
        dir = t.source_dir;
    }
    if (target_remote) {
        if (!fileRemoteReady() || ftClientBusy()) {
            g_file_message = "对端连接不可用";
            return;
        }
        fileRemoteList(dir);
    } else {
        fileLoadLocal(dir);
    }
}

static std::string fileUniqueDirName(const FtListing &list,
                                     const std::string &base)
{
    /* A file with the same name also blocks mkdir, so reserve every entry. */
    std::set<std::string> names;
    for (const FtEntry &e : list.entries) names.insert(e.name);
    if (!names.count(base)) return base;
    for (int i = 1; i < 1000; ++i) {
        const std::string candidate = base + " (" + std::to_string(i) + ")";
        if (!names.count(candidate)) return candidate;
    }
    return std::string();
}

static void fileNewFolder(bool remote)
{
    const FtListing &list = fileListing(remote);
    if (list.path.empty()) {
        g_file_message = "请先进入一个目录";
        return;
    }
    if (remote && (!fileRemoteReady() || ftClientBusy())) return;
    const std::string name = fileUniqueDirName(list, "新建文件夹");
    if (name.empty()) {
        g_file_message = "无法生成文件夹名称";
        return;
    }
    if (remote) {
        if (ftClientMkdir(list.path, name))
            g_file_message = "正在新建文件夹…";
        else
            g_file_message = "无法新建文件夹：连接已关闭或正忙";
    } else {
        const std::string dir = list.path;
        std::string created, error;
        if (ftLocalMkdir(dir, name, created, error)) {
            g_file_message = "已新建文件夹：" + name;
            fileLoadLocal(dir, false);
        } else {
            g_file_message = error;
        }
    }
}

/* ── editable path box ───────────────────────────────────────────────────── */
static void fileStopEdit(bool commit)
{
    if (g_file_edit_side < 0) return;
    const int side = g_file_edit_side;
    const std::string text = g_file_edit_text;
    g_file_edit_side = -1;
    g_file_edit_text.clear();
    g_file_edit_select_all = false;
    SDL_StopTextInput();
    /* SDL_StartTextInput is application-global. If the main window still owns
     * a text field (manual IP, password editor), re-arm it; otherwise leaving
     * the detached path box would silently disable that field. */
    if (g_pw_ask.open || g_set_pw.open || g_screen == SCR_MANUAL_IP)
        SDL_StartTextInput();
    if (!commit) return;
    if (side == 0) {
        fileLoadLocal(text);
    } else {
        if (!fileRemoteReady() || ftClientBusy()) {
            g_file_message = "连接不可用，无法跳转";
            return;
        }
        fileRemoteList(text);
    }
}

static void fileStartEdit(int side)
{
    if (g_file_edit_side == side) return;
    if (g_file_edit_side >= 0) fileStopEdit(false);
    g_file_edit_side = side;
    g_file_edit_text = side == 0 ? g_file_local.path : g_file_remote.path;
    g_file_edit_select_all = true;
    g_file_edit_blink = SDL_GetTicks();
    /* Keep the IME candidate window over the field, not at the window origin. */
    {
        SDL_Rect caret = fileLayout(fileCanvas(g_file_detached)).pathBox[side];
        caret.x = uiPx(caret.x);
        caret.y = uiPx(caret.y);
        caret.w = uiPx(caret.w);
        caret.h = uiPx(caret.h);
        SDL_SetTextInputRect(&caret);
    }
    SDL_StartTextInput();
}

static void fileEditAppend(const std::string &text)
{
    if (g_file_edit_side < 0) return;
    if (g_file_edit_select_all) {
        g_file_edit_text.clear();
        g_file_edit_select_all = false;
    }
    for (unsigned char c : text) {
        if (c < 0x20 || c == 0x7f) continue;
        if (g_file_edit_text.size() >= FILEXFER_MAX_PATH_BYTES) break;
        g_file_edit_text.push_back((char)c);
    }
}

static void fileEditBackspace()
{
    if (g_file_edit_side < 0) return;
    if (g_file_edit_select_all) {
        g_file_edit_text.clear();
        g_file_edit_select_all = false;
        return;
    }
    while (!g_file_edit_text.empty()) {
        const unsigned char c = (unsigned char)g_file_edit_text.back();
        g_file_edit_text.pop_back();
        if ((c & 0xC0) != 0x80) break;
    }
}

/* ── formatting ──────────────────────────────────────────────────────────── */
static std::string fileStateText()
{
    switch (g_file_state) {
    case FT_CLIENT_CONNECTING:    return "正在连接";
    case FT_CLIENT_NEED_PASSWORD: return "等待密码";
    case FT_CLIENT_WAIT_AUTH:     return "等待对方授权";
    case FT_CLIENT_VERIFYING:     return "正在验证";
    case FT_CLIENT_READY:         return ftClientBusy() ? "正在处理" : "已连接";
    case FT_CLIENT_ERROR:         return "连接失败";
    default:                      return "未连接";
    }
}

static std::string fileSizeText(uint64_t bytes)
{
    static const char *unit[] = {"B", "KB", "MB", "GB", "TB"};
    double n = (double)bytes;
    int u = 0;
    while (n >= 1024.0 && u < 4) { n /= 1024.0; ++u; }
    char buf[48];
    if (u == 0) std::snprintf(buf, sizeof(buf), "%llu B",
                              (unsigned long long)bytes);
    else        std::snprintf(buf, sizeof(buf), n >= 100.0 ? "%.0f %s"
                                                          : "%.1f %s", n, unit[u]);
    return buf;
}

static std::string fileDateText(uint64_t mtime, bool compact)
{
    if (!mtime) return "—";
    time_t t = (time_t)std::min<uint64_t>(mtime, FILEXFER_MAX_MTIME);
    struct tm tmv{};
#ifdef _WIN32
    if (localtime_s(&tmv, &t) != 0) return "—";
#else
    if (!localtime_r(&t, &tmv)) return "—";
#endif
    char buf[32] = {};
    if (!std::strftime(buf, sizeof(buf),
                       compact ? "%m/%d %H:%M" : "%Y/%m/%d %H:%M", &tmv))
        return "—";
    return buf;
}

static std::string fileTypeText(const FtEntry &e, bool compact)
{
    if (e.directory) return compact ? "目录" : "文件夹";
    const size_t dot = e.name.find_last_of('.');
    if (dot == std::string::npos || dot + 1 >= e.name.size()) return "文件";
    std::string ext = e.name.substr(dot + 1);
    if (ext.size() > 10) ext.resize(10);
    for (char &c : ext) c = (char)std::tolower((unsigned char)c);
    return ext;
}

/* File rows are classified by their last extension for the icon column; the
 * list is deliberately short so the 16px solid-tile glyphs stay distinct. */
static bool fileExtMatch(const std::string &ext, const char *tokens)
{
    if (ext.empty()) return false;
    const char *p = tokens;
    while (*p) {
        while (*p == ' ') ++p;
        const char *q = p;
        while (*q && *q != ' ') ++q;
        if ((size_t)(q - p) == ext.size() &&
            std::equal(p, q, ext.begin()))
            return true;
        p = q;
    }
    return false;
}

static int fileEntryGlyph(const FtEntry &e)
{
    if (e.directory) return GLYPH_FOLDER;
    const size_t dot = e.name.find_last_of('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= e.name.size())
        return GLYPH_FILE_UNKNOWN;
    std::string ext = e.name.substr(dot + 1);
    if (ext.size() > 10) ext.resize(10);
    for (char &c : ext) c = (char)std::tolower((unsigned char)c);
    if (fileExtMatch(ext, "png jpg jpeg gif bmp webp svg ico tif tiff heic "
                          "heif avif raw psd"))
        return GLYPH_FILE_IMAGE;
    if (fileExtMatch(ext, "mp4 mkv mov avi webm flv wmv m4v mpg mpeg ts "
                          "m2ts 3gp rmvb vob"))
        return GLYPH_FILE_VIDEO;
    if (fileExtMatch(ext, "mp3 wav flac aac ogg m4a wma opus ape mid midi "
                          "aiff alac"))
        return GLYPH_FILE_AUDIO;
    if (fileExtMatch(ext, "zip rar 7z tar gz tgz bz2 xz zst lz cab iso img "
                          "dmg vhd vmdk jar"))
        return GLYPH_FILE_ARCHIVE;
    if (fileExtMatch(ext, "txt md markdown pdf doc docx xls xlsx ppt pptx "
                          "odt ods odp rtf csv tsv epub mobi log"))
        return GLYPH_FILE_DOC;
    if (fileExtMatch(ext, "js mjs cjs tsx mts cts jsx py c h cpp cc cxx hpp "
                          "hh cs java kt kts go rs rb php swift lua pl r sql "
                          "json jsonc yaml yml toml xml html htm css scss less "
                          "vue svelte sh bash zsh bat cmd ps1 vbs"))
        return GLYPH_FILE_CODE;
    if (fileExtMatch(ext, "exe msi msix appx apk ipa deb rpm pkg appimage "
                          "bin com dll so dylib sys"))
        return GLYPH_FILE_EXE;
    return GLYPH_FILE_UNKNOWN;
}

static std::string fileTaskStatusText(const FileTask &t)
{
    switch (t.state) {
    case FTS_ACTIVE: {
        const int pct = t.total
            ? (int)std::min<uint64_t>(100, t.bytes * 100 / t.total) : 0;
        /* Short form: the status column is only ~80 logical px wide. */
        return (t.upload ? "发送 " : "接收 ") + std::to_string(pct) + "%";
    }
    case FTS_DONE:      return t.upload ? "已发送" : "已接收";
    case FTS_FAILED:    return "失败";
    case FTS_CANCELLED: return "已取消";
    default:            return g_file_queue_paused ? "已暂停" : "等待中";
    }
}

/* Called on the GUI thread once per frame. The worker never touches SDL. */
static void drainFileEvents()
{
    FtEvent e;
    while (ftClientPoll(e)) {
        if (!g_file_open) continue;
        g_ui_dirty = true;
        switch (e.type) {
        case FT_EV_STATE:
            g_file_state = e.state;
            if (!e.message.empty()) g_file_message = e.message;
            if (e.state == FT_CLIENT_NEED_PASSWORD) {
                fileStopEdit(false);
                offerPendingFilePassword();
            } else if (g_pw_file_transfer && g_pw_ask.open) {
                closePasswordAsk(false);
            }
            if (e.state == FT_CLIENT_READY) {
                fileRemoteHome();
            }
            if (e.state == FT_CLIENT_DISCONNECTED ||
                e.state == FT_CLIENT_ERROR) {
                g_file_queue_paused = true;
                if (g_file_task_active >= 0 &&
                    g_file_task_active < (int)g_file_tasks.size()) {
                    FileTask &t = g_file_tasks[(size_t)g_file_task_active];
                    t.state = e.status == FT_ERR_CANCELLED ? FTS_CANCELLED
                                                           : FTS_FAILED;
                    if (t.detail.empty()) t.detail = e.message;
                    g_file_refresh_pending = true;
                }
                g_file_task_active = -1;
            }
            break;
        case FT_EV_INFO:
            if (!e.device.empty()) g_file_remote_name = e.device;
            break;
        case FT_EV_LIST: {
            const bool preserve = g_file_refresh_notice;
            if (e.status == FT_OK) {
                if (g_file_remote_push_pending && !g_file_remote.path.empty() &&
                    g_file_remote.path != e.listing.path)
                    filePushHistory(true, g_file_remote.path);
                std::string sel_name;
                if (g_file_remote_sel >= 0 &&
                    g_file_remote_sel < (int)g_file_remote.entries.size())
                    sel_name =
                        g_file_remote.entries[(size_t)g_file_remote_sel].name;
                g_file_remote = std::move(e.listing);
                if (preserve) {
                    g_file_remote_sel = -1;
                    if (!sel_name.empty()) {
                        for (int i = 0; i < (int)g_file_remote.entries.size();
                             ++i) {
                            if (g_file_remote.entries[(size_t)i].name ==
                                sel_name) {
                                g_file_remote_sel = i;
                                break;
                            }
                        }
                    }
                    std::set<std::string> keep;
                    for (const FtEntry &en : g_file_remote.entries)
                        if (g_file_remote_marks.count(en.name))
                            keep.insert(en.name);
                    g_file_remote_marks.swap(keep);
                    const int max_scroll = fileMaxScroll(true);
                    if (g_file_remote_scroll > max_scroll)
                        g_file_remote_scroll = max_scroll;
                    if (g_file_remote_scroll < 0) g_file_remote_scroll = 0;
                } else {
                    fileResetPane(true);
                }
                g_file_refresh_notice = false;
                if (!preserve) g_file_message = "目录已更新";
            } else {
                g_file_refresh_notice = false;
                g_file_message = e.message.empty() ? ftStatusText(e.status)
                                                   : e.message;
            }
            g_file_remote_push_pending = false;
            break;
        }
        case FT_EV_PROGRESS:
            if (g_file_task_active >= 0 &&
                g_file_task_active < (int)g_file_tasks.size()) {
                FileTask &t = g_file_tasks[(size_t)g_file_task_active];
                t.bytes = e.bytes;
                t.total = e.total;
            }
            break;
        case FT_EV_COMPLETE:
            if (e.mkdir) {
                if (e.status == FT_OK) {
                    g_file_message = "已新建文件夹：" + e.name;
                    fileRemoteList(g_file_remote.path, true, false);
                } else if (e.status == FT_ERR_EXISTS) {
                    g_file_message = "同名文件夹已存在";
                    fileRemoteList(g_file_remote.path, true, false);
                } else {
                    g_file_message = e.message.empty() ? ftStatusText(e.status)
                                                       : e.message;
                }
            } else {
                fileTaskComplete(e);
            }
            break;
        case FT_EV_NOTICE:
            if (!e.message.empty()) g_file_message = e.message;
            break;
        }
    }
}

/* True while the receive service is actually up. Derived exclusively from the
 * state machine — never from a persisted preference (auto_receive is only the
 * next-launch preference; the old allow_receive key is ignored at startup). */
static bool receiveRunning()
{
    const int st = g_recv_state.load();
    return st == RSV_STARTING || st == RSV_WAITING || st == RSV_AUTH ||
           st == RSV_STREAMING;
}

static void stopReceiver();

/* Receiving is a background state: starting it keeps the user on the home
 * screen, where the status bar tracks it. Callers that must stay on their
 * screen (设置 → 接收开关) save/restore g_screen around this call. */
static void launchReceiver()
{
    std::string path = sibling("receiver.exe");
#ifndef _WIN32
    path = sibling("receiver");
#endif
    if (g_receiver.active) {
        if (g_recv_state.load() != RSV_FAILED) {
            g_status_note = "接收服务已在运行";
            return;
        }
        /* A failed child (corrupt record / unresponsive) may still own 17081
         * and the SSDP socket. Take the single stop path first, then start a
         * fresh process; spawning on top would only fail or double-bind. */
        stopReceiver();
    }
    if (!binaryExists(path)) {
        g_status_note = "找不到 receiver 程序，请先运行 make";
        {
            std::lock_guard<std::mutex> lk(g_recv_mtx);
            g_recv_error = "not_installed";
            g_recv_peer.clear();
            g_recv_services = RecvServices{};
        }
        g_recv_state = RSV_FAILED;
        g_recv_started_at = 0;
        setScreen(SCR_HOME);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_recv_mtx);
        g_recv_error.clear();
        g_recv_peer.clear();
        g_recv_policy = g_cfg.auth_mode;
        g_recv_services = RecvServices{};
    }
    g_recv_state = RSV_STARTING;
    g_recv_started_at = SDL_GetTicks();
    const unsigned long epoch = ++g_recv_epoch;
    /* --gui: approval requests travel over stdout/stdin (STAT event=auth ↔
     * AUTH|id=…|allow). The pipe is therefore mandatory; 状态控制台 only adds a
     * visible console window (whose stdout is still the pipe, which is why the
     * in-app log window is opened below). */
    const unsigned flags =
        (unsigned)SPAWN_PIPES |
        (g_cfg.show_status_console ? (unsigned)SPAWN_CONSOLE : 0u);
    if (!spawnChild(g_receiver, path,
                    {"--gui", "--accept-files",
                     g_cfg.file_drop_accept ? "1" : "0",
                     "--file-drop", g_cfg.file_drop_send ? "1" : "0",
                     "--accept-file-transfer",
                     g_cfg.file_transfer_accept ? "1" : "0",
                     "--clipboard", g_cfg.clipboard_sync ? "1" : "0"},
                    flags, /*is_receiver=*/true, epoch)) {
        g_status_note = "启动 receiver 失败";
        {
            std::lock_guard<std::mutex> lk(g_recv_mtx);
            g_recv_error = "spawn_failed";
        }
        g_recv_state = RSV_FAILED;
        g_recv_started_at = 0;
        setScreen(SCR_HOME);
        return;
    }
    g_status_note.clear();
    g_recv_started_at = SDL_GetTicks();
    if (g_cfg.show_status_console) {
        if (!g_hidden) {
            openLogWindow();
            if (g_log_win) SDL_RaiseWindow(g_log_win);
        }
        logPush("[gui] 状态控制台模式：receiver 输出显示在应用内日志窗口");
    }
    setScreen(SCR_HOME);
}

/* The single stop path for the receiver. Bumping the generation BEFORE the
 * join invalidates every teardown STAT line the reader may still enqueue, so
 * a queued ready/waiting/stop can never resurrect 等待连接. */
static void stopReceiver()
{
    ++g_recv_epoch;
    if (g_receiver.active) stopChild(g_receiver);
    closeAuthAsk(-1);
    g_recv_started_at = 0;
    g_recv_state = RSV_OFF;
    g_recv_details_open = false;
    {
        std::lock_guard<std::mutex> lk(g_recv_mtx);
        g_recv_peer.clear();
        g_recv_error.clear();
        g_recv_services = RecvServices{};
    }
}

/* 普通开关共用一个定义，负责绘制、命中、编辑和分类未保存标记。 */
struct PreferenceRow {
    SettingsCategory category;
    int id;
    int AppConfig::*value;
    const char *label;
    int y;
    SDL_Rect rect() const { return {SET_LIST_X, y, SET_LIST_W, SET_PREF_H}; }
    bool enabled() const {
#ifdef _WIN32
        return true;
#else
        return id != BTN_SET_AUTOSTART;
#endif
    }
};
static constexpr PreferenceRow kPreferences[] = {
    {SettingsCategory::Startup, BTN_SET_AUTORECV, &AppConfig::auto_receive, "自动开启接收", SET_PREF_Y(0, 0)},
    {SettingsCategory::Startup, BTN_SET_AUTOSTART, &AppConfig::auto_start, "开机自启动", SET_PREF_Y(0, 1)},
    {SettingsCategory::Startup, BTN_SET_CONSOLE, &AppConfig::show_status_console, "状态控制台", SET_PREF_Y(1, 0)},
    {SettingsCategory::Startup, BTN_SET_LOGWIN, &AppConfig::show_log_window, "日志窗口", SET_PREF_Y(1, 1)},
    {SettingsCategory::Sharing, BTN_SET_FILEXFER_ACCEPT, &AppConfig::file_transfer_accept, "允许文件传输", SET_PREF_Y(0, 0)},
    {SettingsCategory::Sharing, BTN_SET_FILEXFER_DETACH, &AppConfig::file_transfer_detach, "文件传输窗口默认分离", SET_PREF_Y(0, 1)},
    {SettingsCategory::Sharing, BTN_SET_FILEDROP_ACCEPT, &AppConfig::file_drop_accept, "允许对端发送文件", SET_PREF_Y(1, 0)},
    {SettingsCategory::Sharing, BTN_SET_FILEDROP_SEND, &AppConfig::file_drop_send, "拖拽到边缘发送文件", SET_PREF_Y(1, 1)},
    {SettingsCategory::Sharing, BTN_SET_CLIPBOARD, &AppConfig::clipboard_sync, "连接时同步剪切板", SET_CLIP_Y},
    {SettingsCategory::Updates, BTN_SET_AUTOCHECK, &AppConfig::auto_check_update, "自动检查更新", SET_CHECK_Y},
};

static bool sectionDirty(SettingsCategory category)
{
    for (const auto &pref : kPreferences)
        if (pref.category == category && g_cfg_edit.*(pref.value) != g_cfg.*(pref.value)) return true;
    switch (category) {
    case SettingsCategory::Security:
        return g_cfg_edit.auth_mode != g_cfg.auth_mode || g_cfg_edit.auth_salt != g_cfg.auth_salt ||
               g_cfg_edit.auth_hash != g_cfg.auth_hash || g_cfg_edit.auth_iter != g_cfg.auth_iter;
    case SettingsCategory::Quality:
        return g_cfg_edit.codec != g_cfg.codec || g_cfg_edit.hw_accel != g_cfg.hw_accel ||
               g_cfg_edit.bitrate_kbps != g_cfg.bitrate_kbps || g_cfg_edit.quality != g_cfg.quality ||
               g_cfg_edit.fps_limit != g_cfg.fps_limit || g_cfg_edit.scale_percent != g_cfg.scale_percent ||
               g_cfg_edit.chroma != g_cfg.chroma || g_cfg_edit.extend_res != g_cfg.extend_res ||
               g_cfg_edit.vdd_mode_write != g_cfg.vdd_mode_write;
    default: return false;
    }
}

static bool settingsDirty()
{
    for (const auto &section : kSettingsSections)
        if (sectionDirty(section.category)) return true;
    /* 全部恢复默认还会更改分类之外的选项。 */
    return g_cfg_edit.theme != g_cfg.theme || g_cfg_edit.stitch_side != g_cfg.stitch_side;
}

static void restoreSettingsPreview()
{
    if (g_cfg_edit.theme != g_cfg.theme) {
        ThemeMode mode = ThemeMode::System;
        themeModeFromKey(g_cfg.theme.c_str(), mode);
        themeSetMode(mode);
    }
    if (g_cfg_edit.show_log_window != g_cfg.show_log_window) {
        if (g_cfg.show_log_window) openLogWindow();
        else closeLogWindow();
    }
}

static void cancelSettings(bool to_home)
{
    restoreSettingsPreview();
    g_cfg_edit = g_cfg;
    g_discard_open = false;
    g_status_note.clear();
    g_status_tone = StatusTone::Info;
    if (to_home) setScreen(SCR_HOME);
    else         g_screen = resolveHomeScreen();
    if (g_screen == SCR_MANUAL_IP) SDL_StartTextInput();
}

static void requestLeaveSettings(bool to_home)
{
    if (settingsDirty()) {
        g_discard_to_home = to_home;
        g_discard_open = true;
        return;
    }
    cancelSettings(to_home);
}

static void selectSettingsCategory(SettingsCategory category)
{
    g_settings_category = category;
    g_press = BTN_NONE;
    g_status_note.clear();
    g_status_tone = StatusTone::Info;
}

static void openSettings(SettingsCategory category = SettingsCategory::Security)
{
    if (g_screen != SCR_SETTINGS) {
        g_cfg_edit = g_cfg;
        g_discard_open = false;
        g_settings_retry = false;
        g_screen = SCR_SETTINGS;
    }
    selectSettingsCategory(category);
}

/* ── receive status bar ──────────────────────────────────────────────────── */
struct RecvView {
    int         state = RSV_OFF;
    std::string policy = "manual";
    std::string peer;
    std::string error;
    RecvServices services;
};

static RecvView recvView()
{
    RecvView v;
    v.state = g_recv_state.load();
    std::lock_guard<std::mutex> lk(g_recv_mtx);
    v.policy = g_receiver.active ? g_recv_policy : g_cfg.auth_mode;
    v.peer = g_recv_peer;
    v.error = g_recv_error;
    v.services = g_recv_services;
    return v;
}

/* 只在主页刷新地址，避免每次鼠标移动都枚举网卡。没有可用网卡时不能
 * 把回环地址当作对端可以连接的地址。 */
static std::string g_local_ip;
static Uint32 g_copy_until = 0;
static bool g_copy_ok = false;

static void refreshLocalAddress()
{
    static Uint32 last = 0;
    const Uint32 now = SDL_GetTicks();
    if (g_copy_until && (Sint32)(now - g_copy_until) >= 0) g_copy_until = 0;
    if (last && now - last < 5000) return;
    last = now;
    std::string ip = getLocalIPAddress();
    if (ip.rfind("127.", 0) == 0 || ip == "0.0.0.0") ip.clear();
    if (ip != g_local_ip) g_copy_until = 0;
    g_local_ip = ip;
}

static const char *recvStateLabel(int st)
{
    switch (st) {
    case RSV_STARTING:  return "正在开启";
    case RSV_WAITING:   return "等待连接";
    case RSV_AUTH:      return "等待授权";
    case RSV_STREAMING: return "正在接收";
    case RSV_FAILED:    return "开启失败";
    default:            return "已关闭";
    }
}

static const char *receivePolicyName(const RecvView &v)
{
    if (v.error == "auth_config") return "密码配置异常";
    if (v.policy == "open") return "允许任意连接";
    return v.policy == "password" ? "仅允许密码连接" : "每次手动授权";
}

static std::string recvStateDetail(const RecvView &v)
{
    switch (v.state) {
    case RSV_STARTING:  return "";
    case RSV_WAITING:   return v.policy == "open" ? "无需验证" : "";
    case RSV_AUTH:
    case RSV_STREAMING: return v.peer;
    case RSV_FAILED:    return v.error.empty() ? "接收服务无法启动" : receiverErrorText(v.error);
    default:            return "";
    }
}

/* One contextual action per state — the single source for the home status
 * bar's right-hand button. Derived from RecvView only, never from config. */
enum RecvAction { RA_NONE, RA_START, RA_STOP, RA_RETRY, RA_SETTINGS };

static RecvAction recvActionFor(const RecvView &v)
{
    switch (v.state) {
    case RSV_OFF:       return RA_START;
    case RSV_STARTING:  return RA_NONE;
    case RSV_WAITING:
    case RSV_AUTH:
    case RSV_STREAMING: return RA_STOP;
    case RSV_FAILED:
        /* A corrupt password record can only be fixed in 接收与安全. */
        return (v.error == "auth_config") ? RA_SETTINGS : RA_RETRY;
    default:            return RA_NONE;
    }
}

static const char *recvActionLabel(const RecvView &v)
{
    switch (recvActionFor(v)) {
    case RA_START:    return "开启接收";
    case RA_STOP:     return "停止接收";
    case RA_RETRY:    return "重试";
    case RA_SETTINGS: return "去设置";
    default:          return "";
    }
}

static int recvActionButton(const RecvView &v)
{
    switch (recvActionFor(v)) {
    case RA_START:
    case RA_RETRY:    return BTN_HOME_RECV_START;
    case RA_STOP:     return BTN_HOME_RECEIVE_STOP;
    case RA_SETTINGS: return BTN_HOME_RECV_SETTINGS;
    default:          return BTN_NONE;
    }
}

static SDL_Color recvStateColor(int st)
{
    switch (st) {
    case RSV_WAITING:
    case RSV_STREAMING: return THEME.success;
    case RSV_AUTH:      return THEME.warning;
    case RSV_FAILED:    return THEME.danger;
    case RSV_STARTING:  return THEME.accent;
    default:            return THEME.textDim;
    }
}

/* ── tray / exit ─────────────────────────────────────────────────────────── */
/* Only an established session (or a pending approval) counts. A receiver that
 * is merely listening — automatic receive with no peer yet — is not a session
 * and must not add a confirmation to 退出. */
static bool hasActiveSession()
{
    if (g_sender.active) return true;
    if (g_file_open && g_file_state != FT_CLIENT_DISCONNECTED &&
        g_file_state != FT_CLIENT_ERROR) return true;
    const int st = g_recv_state.load();
    return st == RSV_AUTH || st == RSV_STREAMING;
}

static bool confirmExit()
{
#ifdef _WIN32
    if (!hasActiveSession()) return true;
    return MessageBoxW(nullptr,
                       L"当前有进行中的会话。退出 Mivara 将结束会话、关闭接收服务"
                       L"并移除虚拟显示器。\n\n确定要退出吗？",
                       L"Mivara 幻屏",
                       MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 |
                           MB_TOPMOST | MB_SETFOREGROUND) == IDYES;
#else
    /* No tray on POSIX: closing the window keeps its old meaning and the
     * session UI still offers a deliberate stop. */
    return true;
#endif
}

/** Exit for real (tray 退出 / 退出 buttons). The SDL_QUIT handler in main()
 *  performs the confirmation exactly once. */
static void requestQuit(bool no_confirm = false)
{
    g_exit_no_confirm = no_confirm;
    g_exit_requested = true;
    SDL_Event q;
    q.type = SDL_QUIT;
    SDL_PushEvent(&q);
}

/** The custom caption close behaves exactly like the native window close:
 *  hide to the tray when one exists, otherwise quit. The SDL_QUIT handler in
 *  main() owns both policies (and the live-session confirmation). */
static void requestWindowClose()
{
    SDL_Event q;
    q.type = SDL_QUIT;
    SDL_PushEvent(&q);
}

static void hideToTray()
{
    if (!trayLive() || g_hidden) return;
    /* A pending prompt (approval / password) is time-limited; hiding the
     * window would make it unanswerable while the deadline keeps running. */
    if (g_auth_ask.open || g_pw_ask.open || g_set_pw.open)
        return;
    SDL_HideWindow(g_win);
    if (g_log_win && g_log_open) SDL_HideWindow(g_log_win);
    if (g_file_win) SDL_HideWindow(g_file_win);
    g_hidden = true;
    if (!g_cfg.tray_hint_shown) {
        /* One time only; the flag lives in config.ini and changes nothing
         * else about the user's settings. */
        trayNotify("Mivara 仍在运行",
                   "关闭窗口不会中断会话。单击托盘图标可恢复，右键菜单可直接连接常用主机或退出。");
        g_cfg.tray_hint_shown = 1;
        configSave(g_cfg);
    }
}

/* Bring the main window to the front even when the foreground lock refuses a
 * background (and elevated) process. The tray click is user input, but plain
 * SetForegroundWindow can still be refused, so fall back to a brief topmost
 * toggle — the same trick the receiver uses for its first extend frame. */
static void raiseMainWindowForeground()
{
#ifdef _WIN32
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(g_win, &info) ||
        info.subsystem != SDL_SYSWM_WINDOWS)
        return;
    HWND hwnd = info.info.win.window;
    if (!hwnd) return;
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
    if (GetForegroundWindow() != hwnd) {
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(hwnd);
    }
#endif
}

#ifdef _WIN32
/* The app draws its own caption strip on a borderless window: the whole
 * header is a native drag area except the real controls. SDL hit-test points
 * are device pixels, like uiPx(). */
static bool headerPointIn(const SDL_Point &p, int x, int y, int w, int h)
{
    const int px = uiCoord(p.x), py = uiCoord(p.y);
    return px >= x && px < x + w && py >= y && py < y + h;
}

static SDL_HitTestResult SDLCALL mainWindowHitTest(
    SDL_Window *, const SDL_Point *area, void *)
{
    if (!area || area->y < 0 || area->y >= uiPx(HEADER_H))
        return SDL_HITTEST_NORMAL;
    if (headerPointIn(*area, HDR_MIN_X, HDR_BTN_Y, HDR_BTN_W, HDR_BTN_H) ||
        headerPointIn(*area, HDR_CLOSE_X, HDR_BTN_Y, HDR_BTN_W, HDR_BTN_H) ||
        headerPointIn(*area, SEG_X, SEG_Y, SEG_W, SEG_H))
        return SDL_HITTEST_NORMAL;
    /* The update chip only occupies its slot while a release is waiting; the
     * rest of the time the same pixels must stay draggable. */
    if (updateBadgeVisible(g_frame_update) &&
        headerPointIn(*area, UPD_BTN_X, UPD_BTN_Y, UPD_BTN_W, UPD_BTN_H))
        return SDL_HITTEST_NORMAL;
    return SDL_HITTEST_DRAGGABLE;
}

/* Removing the caption turns the window into WS_POPUP, which drops the
 * taskbar button; WS_EX_APPWINDOW puts it back so the custom minimize button
 * (and the taskbar) can always restore the window. */
static void ensureMainWindowTaskbarEntry()
{
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(g_win, &info) ||
        info.subsystem != SDL_SYSWM_WINDOWS)
        return;
    HWND hwnd = info.info.win.window;
    if (!hwnd) return;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    ex |= WS_EX_APPWINDOW;
    ex &= ~(LONG_PTR)WS_EX_TOOLWINDOW;
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
}

/* Rounded window corners are a Windows 11 DWM property; resolve it through
 * dwmapi.dll so the build needs no extra import library and Windows 10 simply
 * keeps its square corners. */
static void applyRoundedWindowCorners()
{
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(g_win, &info) ||
        info.subsystem != SDL_SYSWM_WINDOWS)
        return;
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (!dwm) return;
    typedef HRESULT (WINAPI *DwmSetWindowAttributeFn)(HWND, DWORD, LPCVOID,
                                                      DWORD);
    auto setAttr = reinterpret_cast<DwmSetWindowAttributeFn>(
        reinterpret_cast<void *>(GetProcAddress(dwm,
                                                "DwmSetWindowAttribute")));
    if (setAttr) {
        const DWORD cornerPref = 33;   /* DWMWA_WINDOW_CORNER_PREFERENCE */
        const DWORD round = 2;         /* DWMWCP_ROUND                  */
        setAttr(info.info.win.window, cornerPref, &round, sizeof(round));
    }
    FreeLibrary(dwm);
}
#endif

static void showFromTray()
{
    const bool was_hidden = g_hidden;
    g_hidden = false;
    if (was_hidden) {
        SDL_ShowWindow(g_win);
        if (g_log_win && g_log_open) SDL_ShowWindow(g_log_win);
        if (g_file_win) SDL_ShowWindow(g_file_win);
    }
    /* Also covers the minimized-but-not-hidden case: a tray click must always
     * pop the main window, not merely raise an icon in the taskbar. */
    SDL_RestoreWindow(g_win);
    SDL_RaiseWindow(g_win);
    if (was_hidden && g_file_win) SDL_RestoreWindow(g_file_win);
    raiseMainWindowForeground();
}

/* State summary for the tray tooltip (≤127 chars after conversion). */
static std::string trayTooltip()
{
    const RecvView rv = recvView();
    std::string s = "Mivara · ";
    if (g_sender.active) {
        s += sendPhaseLabel();
    } else {
        /* Derived from the receive state machine only. g_cfg.allow_receive is
         * deliberately not consulted: it is no longer a truth source. */
        switch (rv.state) {
        case RSV_STARTING:  s += "正在开启接收";   break;
        case RSV_WAITING:   s += "接收：等待连接"; break;
        case RSV_AUTH:      s += "接收：等待授权"; break;
        case RSV_STREAMING: s += "接收：正在接收"; break;
        case RSV_FAILED:    s += "接收开启失败";   break;
        default:            s += "接收已关闭";     break;
        }
    }
    return s;
}

/* Snapshot for the tray right-click menu: live sessions + connection history.
 * The menu is built on the tray thread from this copy, so it never reads
 * g_hist / g_sender / g_recv_* directly. Listing only live states means an
 * idle app shows no status row at all (没有就不列出来). */
static void trayMenuSync()
{
    TrayMenuState st;
    if (g_sender.active && g_send_phase != SP_IDLE) {
        st.session = sendPhaseLabel();
        st.session_mode = g_child_mode;
        if (g_stitch_reconnecting) st.session += "（重连中）";
        if (!g_last_ip.empty()) st.session += " · " + sendTargetName();
    }
    {
        const RecvView rv = recvView();
        if (rv.state == RSV_STREAMING) {
            st.receiver = "接收：正在接收";
            if (!rv.peer.empty()) st.receiver += " · " + rv.peer;
        }
    }
    st.hosts.reserve(g_hist.size());
    for (const HistEntry &e : g_hist) {
        TrayHostEntry h;
        h.name = e.name;
        h.ip = e.ip;
        h.port = e.port;
        h.dev_id = e.dev_id;
        h.last_mode = sendModeFromKey(e.mode);
        /* The submenu's floating header: what a click would repeat, when it
         * last happened and how often the host was used. */
        h.detail = std::string("上次：") + sendModeLabel(h.last_mode) +
                   " · " + relTime(e.last_used_unix) +
                   " · 共 " + std::to_string(e.use_count) + " 次";
        st.hosts.push_back(h);
    }
    traySetMenuState(st);
}

/* ── screen building ─────────────────────────────────────────────────────── */
/* One modal stack shared by buildButtons(), renderScreen() and onButton(). */
enum Modal {
    MODAL_NONE = 0,
    MODAL_HISTORY,
    MODAL_DISCARD,
    MODAL_SETPW,
    MODAL_PW,
    MODAL_AUTH
};

static Modal topModal()
{
    if (g_auth_ask.open)   return MODAL_AUTH;
    if (g_pw_ask.open)     return MODAL_PW;
    if (g_set_pw.open)     return MODAL_SETPW;
    if (g_discard_open)    return MODAL_DISCARD;
    if (g_history_confirm) return MODAL_HISTORY;
    return MODAL_NONE;
}

static void appendModalButtons()
{
    switch (topModal()) {
    case MODAL_AUTH: {
        const int y = AUTH_DLG_Y + AUTH_DLG_H - 58;
        addButton(AUTH_DLG_X + 200, y, 110, 38, "拒绝", BTN_AUTH_DENY,
                  BTN_V_SECONDARY);
        addButton(AUTH_DLG_X + 322, y, 114, 38, "允许一次", BTN_AUTH_ALLOW,
                  BTN_V_PRIMARY);
        break;
    }
    case MODAL_PW: {
        const SDL_Rect show{PW_SHOW_X, PW_SHOW_Y, 116, 26};
        addButton(show.x, show.y, show.w, show.h,
                  g_pw_ask.show ? "隐藏密码" : "显示密码", BTN_PW_SHOW,
                  BTN_V_SECONDARY);
        const int y = PW_DLG_Y + PW_DLG_H - 58;
        addButton(PW_DLG_X + 200, y, 110, 38, "取消", BTN_PW_CANCEL,
                  BTN_V_SECONDARY);
        addButton(PW_DLG_X + 322, y, 114, 38, "连接", BTN_PW_CONNECT,
                  BTN_V_PRIMARY);
        break;
    }
    case MODAL_SETPW: {
        addButton(SETPW_FIELD_X, SETPW_A_Y, SETPW_FIELD_W, SETPW_FIELD_H, "",
                  BTN_SETPW_FIELD_A, BTN_V_GHOST);
        addButton(SETPW_SHOW_X, SETPW_SHOW_Y - 6, 116, 24, "", BTN_SETPW_SHOW,
                  BTN_V_GHOST);
        const int y = SETPW_DLG_Y + SETPW_DLG_H - 58;
        addButton(SETPW_DLG_X + 200, y, 110, 38, "取消", BTN_SETPW_CANCEL,
                  BTN_V_SECONDARY);
        addButton(SETPW_DLG_X + 322, y, 114, 38, "应用", BTN_SETPW_OK,
                  BTN_V_PRIMARY);
        break;
    }
    case MODAL_HISTORY: {
        const int y = CONFIRM_ACTION_Y;
        addButton(AUTH_DLG_X + 200, y, 110, 38, "取消", BTN_HIST_CANCEL, BTN_V_SECONDARY);
        addButton(AUTH_DLG_X + 322, y, 114, 38, g_pending_remove.ip.empty() ? "清空记录" : "移除记录",
                  BTN_HIST_CONFIRM, BTN_V_DANGER);
        break;
    }
    case MODAL_DISCARD: {
        const int y = CONFIRM_ACTION_Y;
        addButton(AUTH_DLG_X + 200, y, 110, 38, "继续编辑", BTN_DISCARD_KEEP,
                  BTN_V_SECONDARY);
        addButton(AUTH_DLG_X + 322, y, 114, 38, "放弃修改", BTN_DISCARD_CONFIRM,
                  BTN_V_DANGER);
        break;
    }
    default:
        break;
    }
}

/* File-page controls. Called by buildButtons() for the embedded page and by
 * the detached window's own build pass; the caller owns the target list. */
static void buildFileButtons()
{
    const bool detached = g_file_detached;
    const FileLayout L = fileLayout(fileCanvas(detached));
    const bool ready = fileRemoteReady();
    const bool busy = ftClientBusy();
    const bool active = ftClientActive();
    const int max_scroll =
        std::max(0, (int)g_file_tasks.size() - L.task_visible);
    if (g_file_task_scroll > max_scroll) g_file_task_scroll = max_scroll;
    if (g_file_task_scroll < 0) g_file_task_scroll = 0;

    addButton(L.detach.x, L.detach.y, L.detach.w, L.detach.h,
              detached ? "合回" : "分离", BTN_FILE_DETACH, BTN_V_SECONDARY,
              GLYPH_NONE, g_fontS);
    if (!detached)
        addButton(L.backMain.x, L.backMain.y, L.backMain.w, L.backMain.h,
                  "返回", BTN_FILE_BACK, BTN_V_SECONDARY, GLYPH_NONE, g_fontS);

    addButton(L.send[0].x, L.send[0].y, L.send[0].w, L.send[0].h,
              "发送 →", BTN_FILE_UPLOAD, BTN_V_PRIMARY, GLYPH_NONE, g_fontS,
              ready && !busy && fileSideSelectedFiles(false) > 0 &&
                  !g_file_remote.path.empty());
    addButton(L.send[1].x, L.send[1].y, L.send[1].w, L.send[1].h,
              "← 发送", BTN_FILE_DOWNLOAD, BTN_V_PRIMARY, GLYPH_NONE, g_fontS,
              ready && !busy && fileSideSelectedFiles(true) > 0 &&
                  !g_file_local.path.empty());

    static const int back_ids[2] = {BTN_FILE_LOCAL_BACK, BTN_FILE_REMOTE_BACK};
    static const int up_ids[2] = {BTN_FILE_LOCAL_UP, BTN_FILE_REMOTE_UP};
    static const int refresh_ids[2] = {BTN_FILE_LOCAL_REFRESH,
                                       BTN_FILE_REMOTE_REFRESH};
    static const int newdir_ids[2] = {BTN_FILE_LOCAL_NEWDIR,
                                      BTN_FILE_REMOTE_NEWDIR};
    static const int hidden_ids[2] = {BTN_FILE_LOCAL_HIDDEN,
                                      BTN_FILE_REMOTE_HIDDEN};
    static const int roots_ids[2] = {BTN_FILE_LOCAL_ROOTS,
                                     BTN_FILE_REMOTE_ROOTS};
    static const int path_ids[2] = {BTN_FILE_LOCAL_PATH, BTN_FILE_REMOTE_PATH};
    static const int check_all_ids[2] = {BTN_FILE_LOCAL_CHECKALL,
                                         BTN_FILE_REMOTE_CHECKALL};
    static const int row_base[2] = {BTN_FILE_LOCAL_ROW_BASE,
                                    BTN_FILE_REMOTE_ROW_BASE};
    static const int check_base[2] = {BTN_FILE_LOCAL_CHECK_BASE,
                                      BTN_FILE_REMOTE_CHECK_BASE};
    static const char *tool_label[5] = {"", "", "", "", "隐"};
    static const int tool_glyph[5] = {GLYPH_ARROW_LEFT, GLYPH_ARROW_UP,
                                     GLYPH_REFRESH, GLYPH_PLUS, GLYPH_NONE};
    for (int side = 0; side < 2; ++side) {
        const bool remote = side != 0;
        const FtListing &list = fileListing(remote);
        const std::vector<int> vis = fileVisibleIndices(remote);
        const bool can_nav = !remote || (ready && !busy);
        const bool has_hist = !(remote ? g_file_remote_hist
                                       : g_file_local_hist).empty();
        for (int i = 0; i < 5; ++i) {
            const SDL_Rect r = L.toolBtn[side][i];
            if (i == 4) {
                addChoice(r.x, r.y, r.w, r.h, tool_label[i], hidden_ids[side],
                          remote ? g_file_remote_show_hidden
                                 : g_file_local_show_hidden,
                          g_fontS);
                continue;
            }
            int id = BTN_NONE;
            bool on = true;
            switch (i) {
            case 0: id = back_ids[side]; on = has_hist; break;
            case 1: id = up_ids[side];   on = !list.path.empty(); break;
            case 2: id = refresh_ids[side]; break;
            case 3: id = newdir_ids[side];  on = !list.path.empty(); break;
            default: break;
            }
            addButton(r.x, r.y, r.w, r.h, tool_label[i], id, BTN_V_SECONDARY,
                      tool_glyph[i], g_fontS, can_nav && on);
        }
        addButton(L.pathBox[side].x, L.pathBox[side].y, L.pathBox[side].w,
                  L.pathBox[side].h, "", path_ids[side], BTN_V_GHOST,
                  GLYPH_NONE, nullptr, can_nav);
        addButton(L.roots[side].x, L.roots[side].y, L.roots[side].w,
                  L.roots[side].h, "", roots_ids[side], BTN_V_SECONDARY,
                  GLYPH_CHEVRON, g_fontS, can_nav);
        addButton(L.checkAll[side].x, L.checkAll[side].y, L.checkAll[side].w,
                  L.checkAll[side].h, "", check_all_ids[side], BTN_V_GHOST,
                  GLYPH_NONE, nullptr, !vis.empty());
        for (int slot = 0; slot < L.file_visible; ++slot) {
            if (fileEntryAtSlot(remote, slot, fileScroll(remote)) < 0) break;
            const SDL_Rect cb = L.checks[side][slot];
            addButton(cb.x, cb.y, cb.w, cb.h, "",
                      check_base[side] + slot, BTN_V_GHOST);
            const SDL_Rect row = L.rows[side][slot];
            addButton(row.x, row.y, row.w, row.h, "",
                      row_base[side] + slot, BTN_V_GHOST);
        }
    }

    bool any_queued = false, any_finished = false;
    for (const FileTask &t : g_file_tasks) {
        if (t.state == FTS_QUEUED) any_queued = true;
        if (t.state == FTS_DONE || t.state == FTS_FAILED ||
            t.state == FTS_CANCELLED)
            any_finished = true;
    }
    const bool any_active = g_file_task_active >= 0;
    addButton(L.qa[0].x, L.qa[0].y, L.qa[0].w, L.qa[0].h, "全部暂停",
              BTN_FILE_PAUSE, BTN_V_SECONDARY, GLYPH_NONE, g_fontS,
              any_queued && !g_file_queue_paused);
    addButton(L.qa[1].x, L.qa[1].y, L.qa[1].w, L.qa[1].h, "全部开始",
              BTN_FILE_RESUME, BTN_V_SECONDARY, GLYPH_NONE, g_fontS,
              g_file_queue_paused && any_queued);
    addButton(L.qa[2].x, L.qa[2].y, L.qa[2].w, L.qa[2].h, "全部取消",
              BTN_FILE_CANCEL_ALL, BTN_V_SECONDARY, GLYPH_NONE, g_fontS,
              any_queued || any_active);
    addButton(L.qa[3].x, L.qa[3].y, L.qa[3].w, L.qa[3].h, "清除完结任务",
              BTN_FILE_CLEAR_DONE, BTN_V_SECONDARY, GLYPH_NONE, g_fontS,
              any_finished);

    for (int slot = 0; slot < L.task_visible; ++slot) {
        const int idx = g_file_task_scroll + slot;
        if (idx < 0 || idx >= (int)g_file_tasks.size()) break;
        const bool row_active = idx == g_file_task_active;
        addButton(L.taskLoc[slot].x, L.taskLoc[slot].y, L.taskLoc[slot].w,
                  L.taskLoc[slot].h, "定位", BTN_FILE_TASK_LOCATE_BASE + slot,
                  BTN_V_SECONDARY, GLYPH_NONE, g_fontS);
        addButton(L.taskRem[slot].x, L.taskRem[slot].y, L.taskRem[slot].w,
                  L.taskRem[slot].h, row_active ? "取消" : "移除",
                  BTN_FILE_TASK_REMOVE_BASE + slot, BTN_V_SECONDARY,
                  GLYPH_NONE, g_fontS);
    }

    const SDL_Rect f = L.cardFooter;
    if (g_file_state == FT_CLIENT_ERROR ||
        g_file_state == FT_CLIENT_DISCONNECTED) {
        addButton(f.x + f.w - 104, f.y + 3, 92, 22, "重新连接",
                  BTN_FILE_RECONNECT, BTN_V_SECONDARY, GLYPH_NONE, g_fontS);
    } else if (active) {
        addButton(f.x + f.w - 104, f.y + 3, 92, 22,
                  g_file_task_active >= 0 ? "取消当前" : "断开连接",
                  BTN_FILE_CANCEL, BTN_V_SECONDARY, GLYPH_NONE, g_fontS);
    }
}

/* 按钮按整页跳转，末页不重复上一页；滚轮逐行滚动。展开详情或
 * 缩短列表后只校正越界的起点，避免每帧又把末页拉回上一页。 */
static void scrollDeviceList(int delta, bool page = false)
{
    if (g_screen != SCR_HOME && g_screen != SCR_FOUND) return;
    const bool home = g_screen == SCR_HOME;
    int &offset = home ? g_hist_scroll : g_found_scroll;
    const int visible = home ? homeHistVisible() : FOUND_VISIBLE;
    const int total = home ? (int)g_hist.size() : (int)g_devices.size();
    if (delta) g_press = BTN_NONE;
    if (total <= visible) { offset = 0; return; }
    const int last = ((total - 1) / visible) * visible;
    if (offset >= total) offset = last;
    if (!delta) return;
    if (page) {
        const int target = delta > 0 ? (offset / visible + 1) * visible
                                     : ((offset - 1) / visible) * visible;
        offset = std::clamp(target, 0, last);
    } else {
        const int end = std::max(offset, total - visible);
        offset = std::clamp(offset + delta, 0, end);
    }
}

static void addPager(int total, int offset, int visible)
{
    if (total <= visible) return;
    addButton(PAGER_PREV_X, PAGER_Y - PAGER_H / 2, PAGER_BTN_W, PAGER_H,
              "上一页", BTN_PAGE_PREV, BTN_V_SECONDARY, GLYPH_NONE, g_fontS, offset > 0);
    addButton(PAGER_NEXT_X, PAGER_Y - PAGER_H / 2, PAGER_BTN_W, PAGER_H,
              "下一页", BTN_PAGE_NEXT, BTN_V_SECONDARY, GLYPH_NONE, g_fontS, offset + visible < total);
}

static void drawPager(int total, int offset, int visible)
{
    if (total <= visible) return;
    std::string label = std::to_string(offset + 1);
    const int end = std::min(total, offset + visible);
    if (end > offset + 1) label += "–" + std::to_string(end);
    label += " / " + std::to_string(total);
    drawTextV(g_ren, label, PAGER_PREV_X - 14, PAGER_Y, THEME.textDim, g_fontS, ALIGN_RIGHT);
}

static const int kModeGlyph[] = {GLYPH_MIRROR, GLYPH_EXTEND, GLYPH_STITCH};

static void addModeButtons(const SDL_Rect &row, int x, int base)
{
    const int y = row.y + (row.h - MODE_BTN_H) / 2;
    for (int i = 0; i < 3; ++i)
        addButton(x + i * (MODE_BTN_W + MODE_BTN_GAP), y, MODE_BTN_W, MODE_BTN_H,
                  sendModeLabel(i), base + i + 1, BTN_V_MODE, kModeGlyph[i], g_fontS);
    addButton(x + MODE_GROUP_W + MODE_BTN_GAP, y, MODE_BTN_W, MODE_BTN_H,
              "文件", base + 5, BTN_V_MODE, GLYPH_FOLDER, g_fontS);
}

static void buildButtons()
{
    g_frame_update = updateGetInfo();
    g_btn_target = &g_buttons;
    g_buttons.clear();
    g_modal_button_begin = 0;

    /* ── header: appearance switcher (on every screen) ───────────────────── */
    {
        /* sun / moon / monitor — the third cell is 跟随系统 */
        static const int glyph[3] = {GLYPH_SUN, GLYPH_MOON, GLYPH_MONITOR};
        static const int ids[3]   = {BTN_THEME_LIGHT, BTN_THEME_DARK,
                                     BTN_THEME_SYSTEM};
        static const ThemeMode modes[3] = {ThemeMode::Light, ThemeMode::Dark,
                                           ThemeMode::System};
        const ThemeMode m = themeMode();
        for (int i = 0; i < 3; i++)
            addSegment(SEG_CELL_X(i), SEG_Y + SEG_PAD, SEG_CELL_W, SEG_CELL_H,
                       ids[i], m == modes[i], glyph[i]);
    }

    /* ── header: update button (on every screen, only while one is waiting) ─ */
    {
        const UpdateInfo &ui = g_frame_update;
        if (updateBadgeVisible(ui))
            addButton(UPD_BTN_X, UPD_BTN_Y, UPD_BTN_W, UPD_BTN_H, "",
                      BTN_HDR_UPDATE, BTN_V_GHOST);
    }

#ifdef _WIN32
    /* ── header: custom caption buttons (native title bar is removed) ─────── */
    addButton(HDR_MIN_X, HDR_BTN_Y, HDR_BTN_W, HDR_BTN_H, "",
              BTN_HDR_MINIMIZE, BTN_V_GHOST);
    addButton(HDR_CLOSE_X, HDR_BTN_Y, HDR_BTN_W, HDR_BTN_H, "",
              BTN_HDR_CLOSE, BTN_V_GHOST);
#endif

    /* 侧栏导航 */
    {
        const NavTab tab = navTabForScreen(g_screen);
        addNav(NAV_HOME_Y, "主页", BTN_NAV_HOME,     GLYPH_HOME,    tab == NAV_HOME);
        addNav(NAV_SET_Y,  "设置", BTN_NAV_SETTINGS, GLYPH_SLIDERS, tab == NAV_SETTINGS);
    }

    const int cx = CONTENT_CX;
    switch (g_screen) {
    case SCR_HOME: {
        if (homeHasNotice())
            addButton(BODY_X, HOME_BAND_Y, BODY_W, HOME_BAND_H, "", BTN_UPD_NOTICE,
                      BTN_V_GHOST);
        refreshLocalAddress();
        scrollDeviceList(0);
        if (homeSessionCard()) {
            /* A sender session never leaves 主页: the hero card is the whole
             * session UI. A failed attempt keeps the card for its 重试 / 日志 /
             * 关闭. */
            if (g_child_mode == SEND_STITCH && homeSenderSession() &&
                g_send_phase == SP_LIVE) {
                const int cur = stitchSideCurrent();
                for (int i = 0; i < 4; i++) {
                    const int side = kStitchSideOrder[i];
                    addChoice(HOME_STITCH_CHIP_X(i), HOME_STITCH_DIR_Y,
                              ST_DIR_CHIP_W, ST_DIR_CHIP_H, kStitchSideLabel[side],
                              BTN_STITCH_SWITCH_BASE + side, side == cur, g_fontS);
                }
            }
            if (homeSenderFailed()) {
                addButton(HOME_SESSION_FAIL_LOG_X, HOME_SESSION_ACTION_Y,
                          HOME_SESSION_LOG_W, HOME_SESSION_ACTION_H, "日志",
                          BTN_HOME_SESSION_LOG, BTN_V_SECONDARY);
                addButton(HOME_SESSION_CLOSE_X, HOME_SESSION_ACTION_Y,
                          HOME_SESSION_CLOSE_W, HOME_SESSION_ACTION_H, "关闭",
                          BTN_HOME_SESSION_DISMISS, BTN_V_SECONDARY);
                addButton(HOME_SESSION_RETRY_X, HOME_SESSION_ACTION_Y,
                          HOME_SESSION_RETRY_W, HOME_SESSION_ACTION_H, "重试",
                          BTN_HOME_SESSION_RETRY, BTN_V_PRIMARY);
            } else {
                addButton(HOME_SESSION_LOG_X, HOME_SESSION_ACTION_Y,
                          HOME_SESSION_LOG_W, HOME_SESSION_ACTION_H, "日志",
                          BTN_HOME_SESSION_LOG, BTN_V_SECONDARY);
                addButton(HOME_SESSION_STOP_X, HOME_SESSION_ACTION_Y,
                          HOME_SESSION_STOP_W, HOME_SESSION_ACTION_H,
                          std::string("停止") + g_child_label,
                          BTN_HOME_SENDER_STOP, BTN_V_DANGER);
            }
        } else {
            addButton(HOME_CONNECT_X, HOME_CONNECT_Y, HOME_CONNECT_W, HOME_CONNECT_H,
                      "搜索设备", BTN_HOME_CONNECT, BTN_V_PRIMARY, GLYPH_SEARCH);
            addButton(HOME_CONNECT_X + HOME_CONNECT_W + 12, HOME_CONNECT_Y,
                      HOME_CONNECT_W, HOME_CONNECT_H, "手动输入 IP", BTN_FOUND_MANUAL,
                      BTN_V_SECONDARY, GLYPH_NONE, g_font);
        }

        /* 操作、复制和详情的点击区域互不重叠，展开时不移动停止按钮。 */
        const RecvView rv = recvView();
        const int actId = recvActionButton(rv);
        const int y = homeRecvBarActY();
        if (actId != BTN_NONE)
            addButton(RECV_BAR_ACT_X, y, RECV_BAR_ACT_W, RECV_BAR_ACT_H,
                      recvActionLabel(rv), actId, BTN_V_SECONDARY, GLYPH_NONE, g_fontS);
        addButton(RECV_COPY_X, y, 68, RECV_BAR_ACT_H,
                  g_copy_until ? (g_copy_ok ? "已复制" : "复制失败") : "复制 IP",
                  BTN_RECV_COPY_IP, BTN_V_SECONDARY, GLYPH_NONE, g_fontS, !g_local_ip.empty());
        addButton(RECV_DETAIL_X, y, 80, RECV_BAR_ACT_H,
                  g_recv_details_open ? "收起" : "详情", BTN_HOME_RECV_DETAIL,
                  BTN_V_SECONDARY, g_recv_details_open ? GLYPH_CHEVRON_UP : GLYPH_CHEVRON, g_fontS);
        if (g_recv_details_open) {
            if (actId != BTN_HOME_RECV_SETTINGS)
                addButton(RECV_SETTINGS_X, RECV_INFO_Y + 10, 104, 30, "接收与安全",
                          BTN_HOME_RECV_SETTINGS, BTN_V_SECONDARY, GLYPH_NONE, g_fontS);
            addButton(RECV_LOG_X, RECV_INFO_Y + 10, 92, 30,
                      g_log_open ? "关闭日志" : "查看日志", BTN_RECV_LOG, BTN_V_SECONDARY, GLYPH_NONE, g_fontS);
        }
        for (int i = 0; i < homeHistVisible(); ++i) {
            const int idx = i + g_hist_scroll;
            if (idx >= (int)g_hist.size()) break;
            const int id = BTN_HIST_BASE + idx * 10;
            const SDL_Rect row = rcHistRow(i);
            const int by = row.y + (row.h - MODE_BTN_H) / 2;
            addButton(row.x, row.y, HIST_BTN_X - 8 - row.x, row.h, "", id, BTN_V_GHOST);
            addModeButtons(row, HIST_BTN_X, id);
            addButton(HIST_DEL_X, by, 40, MODE_BTN_H, "", id + 4, BTN_V_LINK, GLYPH_TRASH);
        }
        if (!g_hist.empty())
            addButton(BODY_R - 96, homeHistCardY() + 8, 84, 30, "清空记录",
                      BTN_HIST_CLEAR, BTN_V_LINK, GLYPH_NONE, g_fontS);
        addPager((int)g_hist.size(), g_hist_scroll, homeHistVisible());
        break;
    }

    case SCR_SEARCHING:
    case SCR_FOUND:
    case SCR_NOT_FOUND: {
        /* 从搜索到首个结果出现，返回按钮的 ID 和位置都不变化。 */
        addButton(BODY_X, TITLE_Y, SEARCH_BACK_W, SEARCH_BUTTON_H, "← 返回主页",
                  BTN_SEARCH_HOME, BTN_V_SECONDARY, GLYPH_NONE, g_font);
        if (g_screen == SCR_FOUND) {
            scrollDeviceList(0);
            g_painted_found_scroll = g_found_scroll;
            const int n = (int)g_devices.size();
            for (int i = 0; i < FOUND_VISIBLE && i + g_found_scroll < n; ++i)
                addModeButtons(rcFoundRow(i), DEV_BTN_X, BTN_DEV_BASE + i * 10);
            addPager(n, g_found_scroll, FOUND_VISIBLE);
            addButton(BODY_R - 248, TITLE_Y, 112, SEARCH_BUTTON_H, "重新搜索", BTN_FOUND_RESEARCH,
                      BTN_V_PRIMARY, GLYPH_SEARCH, g_fontS);
            addButton(BODY_R - 124, TITLE_Y, 124, SEARCH_BUTTON_H, "手动输入 IP", BTN_FOUND_MANUAL,
                      BTN_V_SECONDARY, GLYPH_NONE, g_fontS);
        } else if (g_screen == SCR_NOT_FOUND) {
            addButton(cx - 166, 444, 160, 44, "继续搜索", BTN_NF_CONTINUE, BTN_V_PRIMARY);
            addButton(cx + 6, 444, 160, 44, "手动输入 IP", BTN_NF_MANUAL, BTN_V_SECONDARY);
        }
        break;
    }

    case SCR_MANUAL_IP:
        addButton(MANUAL_PASTE_X, MANUAL_BOX_Y + 10, 68, 36, "粘贴", BTN_MANUAL_PASTE,
                  BTN_V_SECONDARY, GLYPH_NONE, g_fontS);
        addButton(MANUAL_BOX_X, 412, 124, 44, "返回", BTN_MANUAL_BACK, BTN_V_SECONDARY);
        addButton(MANUAL_BOX_X + 136, 412, MANUAL_BOX_W - 136, 44, "下一步",
                  BTN_MANUAL_CONNECT, BTN_V_PRIMARY);
        break;

    case SCR_FILES: {
        buildFileButtons();
        break;
    }

    case SCR_SETTINGS: {
        for (int i = 0; i < kSettingsCount; ++i) {
            const auto row = settingsMenuRow(i);
            addButton(row.x, row.y, row.w, row.h, "", kSettingsSections[i].id, BTN_V_GHOST);
        }
        addButton(BODY_X, SET_ACT_Y, 148, SET_ACT_H, "恢复全部默认", BTN_SET_RESET, BTN_V_SECONDARY);
        for (const auto &pref : kPreferences) {
            if (pref.category != g_settings_category) continue;
            const auto r = pref.rect();
            addButton(r.x, r.y, r.w, r.h, "", pref.id, BTN_V_GHOST, GLYPH_NONE, nullptr, pref.enabled());
        }
        if (g_settings_category == SettingsCategory::Quality) {
            const char *codecLabels[] = {"自动", "H.264", "H.265", "AV1"};
            const char *codecIds[]    = {"auto", "h264", "h265", "av1"};
            for (int i = 0; i < 4; i++) {
                addChoice(SET_CODEC_X(i), SET_GRID_Y0, SET_CODEC_W, 34,
                          codecLabels[i], BTN_SET_CODEC_BASE + i,
                          g_cfg_edit.codec == codecIds[i]);
            }
            /* Help chip in the card header: hit area only, painted by
             * renderScreen(). */
            addButton(SET_HELP_X, SET_HELP_Y, SET_HELP_W, SET_HELP_W, "",
                      BTN_SET_QUALITY_HELP, BTN_V_GHOST);
            addButton(SET_MINUS_X, SET_ROW_Y(0), SET_STEP_W, 32, "−",
                      BTN_SET_QUALITY_DEC, BTN_V_SECONDARY, GLYPH_NONE, nullptr,
                      g_cfg_edit.bitrate_kbps == 0 && g_cfg_edit.quality > 0);
            addButton(SET_PLUS_X, SET_ROW_Y(0), SET_STEP_W, 32, "+",
                      BTN_SET_QUALITY_INC, BTN_V_SECONDARY, GLYPH_NONE, nullptr,
                      g_cfg_edit.bitrate_kbps == 0 && g_cfg_edit.quality < 51);
            addButton(SET_MINUS_X, SET_ROW_Y(1), SET_STEP_W, 32, "−",
                      BTN_SET_FPS_DEC, BTN_V_SECONDARY, GLYPH_NONE, nullptr,
                      g_cfg_edit.fps_limit > 1);
            addButton(SET_PLUS_X, SET_ROW_Y(1), SET_STEP_W, 32, "+",
                      BTN_SET_FPS_INC, BTN_V_SECONDARY, GLYPH_NONE, nullptr,
                      g_cfg_edit.fps_limit < 240);
            addButton(SET_MINUS_X, SET_ROW_Y(2), SET_STEP_W, 32, "−",
                      BTN_SET_BITRATE_DEC, BTN_V_SECONDARY, GLYPH_NONE, nullptr,
                      g_cfg_edit.bitrate_kbps > 0);
            addButton(SET_PLUS_X, SET_ROW_Y(2), SET_STEP_W, 32, "+",
                      BTN_SET_BITRATE_INC, BTN_V_SECONDARY, GLYPH_NONE, nullptr,
                      g_cfg_edit.bitrate_kbps < 100000);
            const int scaleVals[] = {100, 75, 50};
            const char *scaleLabels[] = {"100%", "75%", "50%"};
            for (int i = 0; i < 3; i++)
                addChoice(SET_LIST_R - 232 + i * 80, SET_STREAM_Y(1), 72, 32,
                          scaleLabels[i], BTN_SET_SCALE_BASE + i,
                          g_cfg_edit.scale_percent == scaleVals[i]);
            const char *chromaIds[] = {"420", "444"};
            const char *chromaLabels[] = {"4:2:0", "4:4:4"};
            for (int i = 0; i < 2; i++)
                addChoice(SET_LIST_R - 152 + i * 80, SET_STREAM_Y(2), 72, 32,
                          chromaLabels[i], BTN_SET_CHROMA_BASE + i,
                          g_cfg_edit.chroma == chromaIds[i]);
            addButton(SET_LIST_X, SET_TOGGLE_Y0, SET_LIST_W, SET_PREF_H, "",
                      BTN_SET_HW, BTN_V_GHOST);
        } else if (g_settings_category == SettingsCategory::Updates) {
            const bool canDl = updateDownloadSupported();
            const UpdateInfo &ui = g_frame_update;
            const int y = SET_UPD_BTN_Y;
            if (ui.state == UpdateState::Available && !ui.stale &&
                ui.installable)
                addButton(SET_UPD_X(0), y, 126, 32,
                          updateIsIgnored(ui) ? "取消忽略" : "忽略此版本",
                          BTN_SET_UPD_IGNORE, BTN_V_SECONDARY);
            if (ui.state == UpdateState::Failed ||
                (ui.state == UpdateState::Available && canDl &&
                 ui.installable && !ui.stale))
                addButton(SET_UPD_X(1), y, 126, 32, "打开下载页", BTN_SET_UPD_PAGE,
                          BTN_V_SECONDARY);
            if (ui.state == UpdateState::Available &&
                (ui.stale || !ui.installable))
                addButton(SET_UPD_X(1), y, 126, 32, "重试", BTN_SET_UPD_CHECK,
                          BTN_V_SECONDARY);
            const char *lbl = "检查更新";
            int id = BTN_SET_UPD_CHECK;
            if (ui.state == UpdateState::Available) {
                if (canDl && ui.installable) {
                    lbl = "下载更新"; id = BTN_SET_UPD_DL;
                } else {
                    lbl = "打开下载页"; id = BTN_SET_UPD_PAGE;
                }
            } else if (ui.state == UpdateState::Downloading) {
                lbl = "取消下载"; id = BTN_SET_UPD_CANCEL;
            } else if (ui.state == UpdateState::Downloaded) {
                lbl = "立即安装"; id = BTN_SET_UPD_INSTALL;
            } else if (ui.state == UpdateState::Failed) {
                lbl = "重试";
                id = (ui.is_download && !ui.remote_tag.empty()) ? BTN_SET_UPD_DL
                                                               : BTN_SET_UPD_CHECK;
            }
            const bool checking = ui.state == UpdateState::Checking;
            addButton(SET_UPD_X(2), y, 126, 32, checking ? "检查中…" : lbl, id,
                      BTN_V_PRIMARY, GLYPH_NONE, nullptr, !checking);
        } else if (g_settings_category == SettingsCategory::Security) {
            addButton(SET_LIST_X, SEC_TOGGLE_Y, SET_LIST_W, SET_PREF_H, "",
                      BTN_SET_ALLOW_RECV, BTN_V_GHOST);
            for (int i = 0; i < 3; i++)
                addButton(SET_LIST_X, SEC_POLICY_Y(i), SET_LIST_W, 38, "",
                          kAuthModeBtn[i], BTN_V_GHOST);
            addButton(SET_LIST_R - 96, SEC_PW_ROW_Y - 8, 96, 28,
                      g_cfg_edit.auth_hash.empty() ? "设置" : "修改",
                      BTN_SET_PW_EDIT, BTN_V_SECONDARY);
        }

        /* 写入成功但热更新失败时，保留重试入口。 */
        if (settingsDirty() || g_settings_retry) {
            addButton(BODY_R - 252, SET_ACT_Y, 110, SET_ACT_H, "取消", BTN_SET_CANCEL, BTN_V_SECONDARY);
            addButton(BODY_R - 130, SET_ACT_Y, 130, SET_ACT_H, "保存设置", BTN_SET_OK, BTN_V_PRIMARY);
        } else {
            addButton(BODY_R - 110, SET_ACT_Y, 110, SET_ACT_H, "完成", BTN_SET_CANCEL, BTN_V_SECONDARY);
        }
        break;
    }
    }

    g_modal_button_begin = g_buttons.size();
    appendModalButtons();
}

/* ── stat panel text ─────────────────────────────────────────────────────── */
/* The sender reports the concrete encoder ("h264 (nvenc)", "h264_x264").
 * codecDisplay() already put the friendly name on the line, so repeating the
 * raw token reads as "H.264 (h264 (nvenc))" — keep only the distinguishing
 * part. */
static std::string codecDetail(const std::string &impl)
{
    if (impl.empty()) return "";
    const size_t lp = impl.find('(');
    if (lp != std::string::npos) {
        const size_t rp = impl.rfind(')');
        return (rp > lp + 1) ? impl.substr(lp + 1, rp - lp - 1)
                             : impl.substr(lp + 1);
    }
    static const char *kNames[] = {"h264", "h265", "hevc", "av1", "raw"};
    for (const char *n : kNames) {
        const size_t len = std::strlen(n);
        if (impl.size() < len || impl.compare(0, len, n) != 0) continue;
        /* Bare codec token — raw arrives exactly like this, so there is no
         * separator to strip and nothing left to say. */
        if (impl.size() == len) return "";
        if (impl[len] == ' ' || impl[len] == '_' || impl[len] == '-')
            return impl.substr(len + 1);
    }
    return impl;
}

static std::string statLine1(const LiveStats &s)
{
    std::string out = codecDisplay(s.codec);
    const std::string detail = codecDetail(s.codec);
    if (!detail.empty()) out += " (" + detail + ")";
    if (!s.fps.empty()) out += "   " + s.fps + " fps";
    if (!s.kbps.empty()) out += "   " + fmtMbps(s.kbps);
    return out;
}

static std::string statLine2(const LiveStats &s)
{
    std::string out;
    if (!s.src.empty() && !s.dst.empty()) out = s.src + "→" + s.dst;
    else if (!s.src.empty()) out = s.src;
    if (!s.mode.empty()) {
        /* the wire value is English; the rest of the UI is not */
        const std::string m = (s.mode == "extend") ? "扩展"
                            : (s.mode == "stitch") ? "拼接"
                            : (s.mode == "mirror") ? "投屏"
                                                   : s.mode;
        out += (out.empty() ? "" : "   ") + m;
    }
    if (!s.quality.empty()) out += (out.empty() ? "" : "   ") + std::string("Q") + s.quality;
    return out;
}

/* 控制状态 for the home stitch card. The reconnect warning is the only tone
 * that differs from the rest of the row: the session is alive but the link is
 * not, and the stop button must stay reachable. */
static std::string stitchControlHint(SDL_Color &color)
{
    LiveStats s;
    {
        std::lock_guard<std::mutex> lk(g_stats_mtx);
        s = g_stats;
    }
    color = THEME.textDim;
    /* An authorization note outranks the reconnect warning: a reconnect reruns
     * the handshake, and with 每次手动授权 the peer is showing its approval
     * dialog right now. Hiding that behind "网络恢复后会继续" would tell the
     * user to wait while the peer is waiting for them. */
    if (!g_auth_wait_note.empty()) {
        color = g_stitch_reconnecting ? THEME.warning : sendPhaseColor();
        return (g_stitch_reconnecting ? std::string("重连：") : std::string()) +
               g_auth_wait_note;
    }
    if (g_stitch_reconnecting) {
        color = THEME.warning;
        return std::string(kStitchReconnectNote) +
               "…网络恢复后会继续，可点「停止」结束会话";
    }
    if (g_send_phase != SP_LIVE) {
        color = sendPhaseColor();
        if (g_send_phase == SP_PASSWORD) return "请在弹窗中输入连接密码";
        if (g_send_phase == SP_CONNECTING) return "正在建立连接，请稍候…";
        if (g_send_phase == SP_FAILED) {
            /* A finished attempt carries its own copy of the reason, because
             * g_status_note is cleared by openSettings/cancelSettings/save and
             * can be overwritten by an unrelated action. A live child with a
             * stale launch-time note must not have that dressed up as the
             * failure either — read the sender's own error. */
            if (!g_sender.active && !g_sender_fail_reason.empty())
                return g_sender_fail_reason;
            if (s.valid && s.event == "error" && !s.msg.empty())
                return senderErrorText(s.msg);
            if (!g_sender.active && !g_status_note.empty()) return g_status_note;
            return "连接失败";
        }
        return sendPhaseLabel();
    }
    int side = kvmSideFromKey(s.side.c_str());
    if (side < 0) side = g_stitch_launch_side;
    if (s.valid && s.event == "stitch") {
        if (s.state == "reconnecting") {
            color = THEME.warning;
            return std::string(kStitchReconnectNote) +
                   "…网络恢复后会继续，可点「停止」结束会话";
        }
        if (s.state == "waiting") return "等待对方确认…";
        if (s.state == "remote")
            return std::string("已接管对方键鼠 · Ctrl+Alt+Shift+Q 或移出对方") +
                   kStitchBackEdge[side] + "返回";
    }
    return std::string("光标移到屏幕") + kStitchEnterEdge[side] +
           "即可控制对方";
}

/* 连接状态 text for the home session card, used while mirror/extend are still
 * connecting (or after a failure). */
static std::string senderSessionHint(SDL_Color &color)
{
    if (!g_auth_wait_note.empty()) {
        color = sendPhaseColor();
        return g_auth_wait_note;
    }
    color = sendPhaseColor();
    if (g_send_phase == SP_PASSWORD) return "请在弹窗中输入连接密码";
    if (g_send_phase == SP_CONNECTING) return "正在建立连接，请稍候…";
    if (g_send_phase == SP_FAILED) {
        if (!g_sender.active && !g_sender_fail_reason.empty())
            return g_sender_fail_reason;
        LiveStats s;
        {
            std::lock_guard<std::mutex> lk(g_stats_mtx);
            s = g_stats;
        }
        if (s.valid && s.event == "error" && !s.msg.empty())
            return senderErrorText(s.msg);
        if (!g_sender.active && !g_status_note.empty()) return g_status_note;
        return "连接失败";
    }
    return sendPhaseLabel();
}

/* The hero card while a sender session runs (or a failed attempt awaits
 * retry). Mirror/extend always show the live stats the old 连接详情 panel
 * used to hide behind a toggle; stitch shows the four-way direction switch and
 * its control hint. The chips and buttons are BTN_V_* cells painted by the
 * common button pass, not here. */
static void drawHomeSessionCard(SDL_Renderer *ren, SDL_Rect card)
{
    const bool stitch = (g_child_mode == SEND_STITCH);
    const bool failed = homeSenderFailed();
    const bool live = (g_send_phase == SP_LIVE);
    const bool reconnect = (stitch && live && g_stitch_reconnecting);

    const int left = card.x + PAD;
    const int full_w = card.w - PAD * 2;
    SDL_Rect tile{left, card.y + 18, 46, 46};
    fillRoundRect(ren, tile, 11,
                  failed ? THEME.dangerTint
                         : (live ? (reconnect ? THEME.warningTint
                                              : THEME.successTint)
                                 : THEME.primaryTint));
    drawGlyph(ren, kModeGlyph[g_child_mode], tile.x + tile.w / 2, tile.y + tile.h / 2, 24,
              failed ? THEME.onDangerTint
                     : (live ? (reconnect ? THEME.onWarningTint
                                          : THEME.onSuccessTint)
                             : THEME.onPrimaryTint));

    const int text_x = left + 62;
    /* "正在拼接" in green would claim the link is healthy during a reconnect;
     * the warning tone + label match the 控制状态 row and the tile. */
    const std::string phase = failed ? "连接失败"
                            : (reconnect ? "正在重连拼接" : sendPhaseLabel());
    /* The failed card has three buttons, so its title fits up to the leftmost
     * one (日志), not the live card's 日志 position. */
    const int title_right = failed ? HOME_SESSION_FAIL_LOG_X : HOME_SESSION_LOG_X;
    drawTextV(ren, fitText(phase, g_fontB, title_right - 12 - text_x),
              text_x, card.y + 29,
              failed ? THEME.danger
                     : (reconnect ? THEME.warning : sendPhaseColor()),
              g_fontB, ALIGN_LEFT);
    const std::string addr = sendTargetEndpoint();
    const std::string name = sendTargetName();
    const std::string sub = (name == g_last_ip) ? addr :
        fitText(truncateUtf8(name, 48), g_fontS, title_right - text_x - 202) + "   ·   " + addr;
    drawTextV(ren, fitText(sub, g_fontS, title_right - 12 - text_x),
              text_x, card.y + 56, THEME.textDim, g_fontS);
    drawHairline(ren, left, card.y + 81, full_w, 1, THEME.border);
    if (stitch) {
        SDL_Color hint_color = THEME.textDim;
        const std::string hint = stitchControlHint(hint_color);
        const int dir_y = HOME_STITCH_DIR_Y + ST_DIR_CHIP_H / 2;
        drawTextV(ren, "对方位置", left, dir_y, THEME.text, g_fontBS);
        if (!live)
            drawTextV(ren, std::string(kStitchSideLabel[stitchSideCurrent()]) +
                               "（连接后可切换）",
                      HOME_STITCH_CHIP_X(0), dir_y, THEME.textDim, g_fontS);
        drawTextV(ren, "控制状态", left, card.y + 144, THEME.text, g_fontBS);
        drawTextV(ren, fitText(hint, g_fontS, full_w - ST_DIR_CAPTION_W),
                  HOME_STITCH_CHIP_X(0), card.y + 144, hint_color, g_fontS);
        return;
    }

    const int row1_y = card.y + 96;
    const int row2_y = card.y + 134;
    if (live) {
        LiveStats s;
        {
            std::lock_guard<std::mutex> lk(g_stats_mtx);
            s = g_stats;
        }
        if (s.valid && s.event == "error") {
            drawText(ren, fitText("错误：" + senderErrorText(s.msg), g_font,
                                  full_w),
                     left, row1_y, THEME.danger, g_font);
        } else if (s.valid && s.event != "start" && s.event != "stop") {
            const std::string l1 = statLine1(s);
            if (!l1.empty())
                drawText(ren, fitText(l1, g_fontB, full_w), left,
                         row1_y, THEME.text, g_fontB);
            const std::string l2 = statLine2(s);
            if (!l2.empty())
                drawText(ren, fitText(l2, g_fontS, full_w), left,
                         row2_y, THEME.textDim, g_fontS);
        } else {
            drawText(ren, "等待统计数据…", left, row1_y, THEME.textDim,
                     g_font);
        }
        return;
    }

    SDL_Color note_color = THEME.textDim;
    const std::string note = senderSessionHint(note_color);
    drawTextV(ren, fitText(note, g_font, full_w), left, card.y + 124, note_color, g_font);
}

/* ── authorization and settings modals ──────────────────────────────────────
 * Only topModal() is painted here, matching buildButtons() and onButton(). */
static void drawAuthDialogs(SDL_Renderer *ren)
{
    if (topModal() == MODAL_HISTORY || topModal() == MODAL_DISCARD) {
        fillRoundRect(ren, {0, 0, WIN_W, WIN_H}, 0, withAlpha(BLACK, 0x66));
        const SDL_Rect card{AUTH_DLG_X, CONFIRM_Y, AUTH_DLG_W, CONFIRM_H};
        drawCard(ren, card, CARD_R);
        const int x = card.x + PAD;
        if (topModal() == MODAL_DISCARD) {
            drawTextV(ren, "放弃未保存的修改？", x, card.y + 56, THEME.text, g_fontB);
        } else {
            const bool all = g_pending_remove.ip.empty();
            const std::string title = all ? "清空全部 " + std::to_string(g_hist.size()) + " 条连接记录？" : "移除连接记录？";
            drawTextV(ren, title, x, card.y + 38, THEME.text, g_fontB);
            const std::string label = all ? "不会断开会话或删除文件" :
                g_pending_remove.ip + ":" + std::to_string(g_pending_remove.port) +
                (g_pending_remove.name == g_pending_remove.ip ? "" : "    " + g_pending_remove.name);
            drawTextV(ren, fitText(label, g_font, card.w - 2 * PAD), x, card.y + 78, THEME.textDim, g_font);
        }
        return;
    }
    if (topModal() == MODAL_AUTH) {
        fillRoundRect(ren, SDL_Rect{0, 0, WIN_W, WIN_H}, 0, withAlpha(BLACK, 0x66));
        const SDL_Rect card{AUTH_DLG_X, AUTH_DLG_Y, AUTH_DLG_W, AUTH_DLG_H};
        drawCard(ren, card, CARD_R);
        const int x = AUTH_DLG_X + 24;
        drawText(ren, "有一台设备请求连接", x, AUTH_DLG_Y + 22, THEME.text,
                 g_fontB);
        const std::string name = g_auth_ask.dev.empty() ? "未知设备"
                                                        : g_auth_ask.dev;
        drawText(ren, fitText(name, g_font, AUTH_DLG_W - 48), x,
                 AUTH_DLG_Y + 62, THEME.text, g_font);
        drawText(ren, g_auth_ask.ip.empty() ? "地址未知" : g_auth_ask.ip, x,
                 AUTH_DLG_Y + 90, THEME.textDim, g_fontS);
        drawText(ren,
                 g_auth_ask.req == "files"
                     ? "请求：文件传输（浏览、上传和下载）"
                     : g_auth_ask.req == "stitch"
                           ? "请求：拼接控制（键盘与鼠标）"
                           : "请求：视频连接（投屏或扩展）",
                 x, AUTH_DLG_Y + 116, THEME.textDim, g_fontS);
        const long leftMs = (long)g_auth_ask.deadline - (long)SDL_GetTicks();
        const int secs = leftMs > 0 ? (int)(leftMs / 1000) + 1 : 0;
        drawText(ren, secs > 0 ? "若 " + std::to_string(secs) +
                                     " 秒内未选择，将自动拒绝"
                               : "正在自动拒绝…",
                 x, AUTH_DLG_Y + 142, THEME.textDim, g_fontS);
        return;
    }
    if (topModal() == MODAL_PW) {
        fillRoundRect(ren, SDL_Rect{0, 0, WIN_W, WIN_H}, 0, withAlpha(BLACK, 0x66));
        const SDL_Rect card{PW_DLG_X, PW_DLG_Y, PW_DLG_W, PW_DLG_H};
        drawCard(ren, card, CARD_R);
        const int x = PW_DLG_X + 24;
        drawText(ren, "对方要求连接密码", x, PW_DLG_Y + 22, THEME.text, g_fontB);
        drawText(ren, "4–8 个字符，字母不区分大小写", x, PW_DLG_Y + 54,
                 THEME.textDim, g_fontS);

        const SDL_Rect field{PW_FIELD_X, PW_FIELD_Y, PW_FIELD_W, PW_FIELD_H};
        drawRoundRect(ren, field, THEME.radius, THEME.surfaceAlt,
                      g_pw_ask.error.empty() ? THEME.border : THEME.danger);
        std::string shown = g_pw_ask.show
                                ? g_pw_ask.text
                                : std::string(g_pw_ask.text.size(), '*');
        drawTextIn(ren, shown.empty() ? "密码" : shown, field,
                   shown.empty() ? THEME.textDim : THEME.text, g_font,
                   ALIGN_LEFT, 14);
        int textW = 0, textH = 0;
        TTF_SizeUTF8(g_font, shown.c_str(), &textW, &textH);
        const int caretX = field.x + 14 + (shown.empty() ? 0 : uiCoord(textW));
        fillRoundRect(ren, SDL_Rect{caretX, field.y + 10, 1, field.h - 20}, 0,
                      THEME.border);

        if (!g_pw_ask.error.empty())
            drawText(ren, g_pw_ask.error, x, PW_SHOW_Y + 26, THEME.danger,
                     g_fontS);
        return;
    }
    if (topModal() == MODAL_SETPW) {
        fillRoundRect(ren, SDL_Rect{0, 0, WIN_W, WIN_H}, 0, withAlpha(BLACK, 0x66));
        const SDL_Rect card{SETPW_DLG_X, SETPW_DLG_Y, SETPW_DLG_W, SETPW_DLG_H};
        drawCard(ren, card, CARD_R);
        const int x = SETPW_DLG_X + 24;
        const bool changing = !g_cfg_edit.auth_hash.empty();
        drawText(ren, changing ? "修改连接密码" : "设置连接密码", x,
                 SETPW_DLG_Y + 18, THEME.text, g_fontB);
        drawText(ren, "4–8 个字符，字母不区分大小写", x,
                 SETPW_DLG_Y + 52, THEME.textDim, g_fontS);

        auto pwField = [&](const std::string &val, int y) {
            const SDL_Rect rc{x, y, SETPW_FIELD_W, SETPW_FIELD_H};
            drawRoundRect(ren, rc, THEME.radius, THEME.surfaceAlt,
                          g_set_pw.err.empty() ? THEME.primary
                                               : THEME.danger);
            std::string shown = g_set_pw.show ? val
                                             : std::string(val.size(), '*');
            drawTextIn(ren, shown.empty() ? "请输入" : shown, rc,
                       shown.empty() ? THEME.textDim : THEME.text, g_font,
                       ALIGN_LEFT, 12);
        };
        pwField(g_set_pw.a, SETPW_A_Y);

        drawTextV(ren, g_set_pw.show ? "隐藏密码" : "显示密码", SETPW_SHOW_X,
                  SETPW_SHOW_Y + 8, THEME.accent, g_fontS, ALIGN_LEFT);
        if (!g_set_pw.err.empty())
            drawText(ren, fitText(g_set_pw.err, g_fontS, SETPW_FIELD_W), x,
                     SETPW_SHOW_Y + 24, THEME.danger, g_fontS);
    }
}

/* ── screen rendering ────────────────────────────────────────────────────── */
/* ── chrome ──────────────────────────────────────────────────────────────── */
static void drawSidebar()
{
    fillRoundRect(g_ren, {0, HEADER_H, NAV_W, WIN_H - HEADER_H}, 0, THEME.surface);
    drawHairline(g_ren, NAV_W - 1, HEADER_H, 1, WIN_H - HEADER_H, THEME.border);
    drawTextV(g_ren, fitText("v" MIVARA_VERSION, g_fontS, NAV_ITEM_W), NAV_W / 2,
              WIN_H - 30, THEME.textDim, g_fontS, ALIGN_CENTER);
}

static void drawHeader()
{
    fillRoundRect(g_ren, SDL_Rect{0, 0, WIN_W, HEADER_H}, 0, THEME.surface);
    drawHairline(g_ren, 0, HEADER_H - 1, WIN_W, 1, THEME.border);
    /* 复用应用自带的原版图标；纹理与字形一样，随渲染器释放。 */
    long long key;
    SDL_Texture *brand = maskCacheGet(g_ren, MK_BRAND, 0, 0, key);
    if (!brand) brand = maskCachePut(g_ren, key, mivaraCreateIconSurface(), true);
    if (brand) {
        const SDL_Rect dst{PAD, (HEADER_H - 32) / 2, 32, 32};
        SDL_RenderCopy(g_ren, brand, nullptr, &dst);
    } else {
        drawGlyph(g_ren, GLYPH_LOGO, PAD + 16, HEADER_H / 2, 28, THEME.accent);
    }
    drawTextV(g_ren, "Mivara 幻屏", HDR_WORD_X, HEADER_H / 2, THEME.text, g_fontBS);
    /* update button — ghost hit area, painted here because its fill encodes the
     * update state: tinted while a release waits, green once it is on disk,
     * with a progress bar under the glyph while it downloads. */
    {
        const UpdateInfo &ui = g_frame_update;
        if (updateBadgeVisible(ui)) {
            const SDL_Rect r{UPD_BTN_X, UPD_BTN_Y, UPD_BTN_W, UPD_BTN_H};
            const int rad = THEME.radius - 4;
            const bool done = (ui.state == UpdateState::Downloaded);
            fillRoundRect(g_ren, r, rad,
                          done ? THEME.successTint : THEME.primaryTint);
            if (g_hot == BTN_HDR_UPDATE || g_press == BTN_HDR_UPDATE)
                fillRoundRect(g_ren, r, rad, withAlpha(WHITE, 0x1F));
            drawGlyph(g_ren, GLYPH_REFRESH, r.x + r.w / 2, r.y + r.h / 2 - 2, 18,
                      done ? THEME.onSuccessTint : THEME.onPrimaryTint);
            if (ui.state == UpdateState::Downloading) {
                int p = updateProgress();
                p = (p < 0) ? 0 : (p > 100 ? 100 : p);
                const SDL_Rect track{r.x + 5, r.y + r.h - 6, r.w - 10, 3};
                fillRoundRect(g_ren, track, 1, THEME.surface);
                if (p > 0) {
                    SDL_Rect fill{track.x, track.y, track.w * p / 100, track.h};
                    if (fill.w > 0) fillRoundRect(g_ren, fill, 1, THEME.primary);
                }
            }
        }
    }
    /* appearance switcher: a track with three choice cells on top of it */
    fillRoundRect(g_ren, {SEG_X, SEG_Y, SEG_W, SEG_H}, THEME.radius, THEME.surfaceAlt);
#ifdef _WIN32
    /* custom caption buttons — ghost hit areas painted here so the close
     * button can use the danger tone on hover like a native caption */
    {
        const SDL_Rect minr{HDR_MIN_X, HDR_BTN_Y, HDR_BTN_W, HDR_BTN_H};
        const SDL_Rect clsr{HDR_CLOSE_X, HDR_BTN_Y, HDR_BTN_W, HDR_BTN_H};
        const bool min_on = (g_hot == BTN_HDR_MINIMIZE ||
                             g_press == BTN_HDR_MINIMIZE);
        const bool close_on = (g_hot == BTN_HDR_CLOSE ||
                               g_press == BTN_HDR_CLOSE);
        /* Separate the app controls from the window controls. */
        drawHairline(g_ren, HDR_MIN_X - 8, HDR_BTN_Y + 5, 1,
                     HDR_BTN_H - 10, THEME.border);
        if (min_on)
            fillRoundRect(g_ren, minr, THEME.radius - 4, THEME.hover);
        if (close_on)
            fillRoundRect(g_ren, clsr, THEME.radius - 4, THEME.dangerTint);
        drawTextIn(g_ren, "−", minr, THEME.text, g_fontB, ALIGN_CENTER);
        drawTextIn(g_ren, "×", clsr, close_on ? THEME.danger : THEME.text,
                   g_fontB, ALIGN_CENTER);
    }
#endif
}

/* ── file page drawing ───────────────────────────────────────────────────── */
static SDL_Color fileStateColor()
{
    if (g_file_state == FT_CLIENT_READY) return THEME.success;
    if (g_file_state == FT_CLIENT_ERROR) return THEME.danger;
    if (g_file_state == FT_CLIENT_DISCONNECTED) return THEME.textDim;
    return THEME.accent;
}

static SDL_Color fileTaskColor(const FileTask &t)
{
    switch (t.state) {
    case FTS_DONE:      return THEME.success;
    case FTS_FAILED:    return THEME.danger;
    case FTS_ACTIVE:    return THEME.accent;
    case FTS_CANCELLED: return THEME.textDim;
    default:            return g_file_queue_paused ? THEME.warning
                                                   : THEME.textDim;
    }
}

static void fileDrawCheck(SDL_Renderer *ren, const SDL_Rect &r, bool on,
                          bool hot)
{
    drawRoundRect(ren, r, 4, on ? THEME.primary : THEME.surface,
                  on ? (hot ? THEME.primaryHover : THEME.primary)
                     : (hot ? THEME.primary : THEME.border));
    if (on) drawGlyph(ren, GLYPH_CHECK, r.x + r.w / 2, r.y + r.h / 2, 14, THEME.onPrimary);
}

static int fileDrawChip(SDL_Renderer *ren, int x, int y, const char *text,
                        SDL_Color fill, SDL_Color ink)
{
    const SDL_Rect r{x, y, 36, 18};
    fillRoundRect(ren, r, 9, fill);
    drawTextIn(ren, text, r, ink, g_fontS, ALIGN_CENTER);
    return r.w;
}

/* User-resizable right-hand column widths (logical px); 名称 takes the rest. */
static int g_file_col_date = FILE_COL_FULL_DATE;
static int g_file_col_type = 54;
static int g_file_col_size = 62;

struct FileCols {
    int name_x, name_w, date_x, date_w, type_x, type_w, size_x, size_w;
};
static FileCols fileCols(const SDL_Rect &p)
{
    FileCols c{};
    /* 修改日期/类型/大小可拖动表头分隔线调整，名称列占用剩余宽度。
     * Measured at 14 px: "MM/DD HH:MM" ~77 px, "YYYY/MM/DD HH:MM" ~115 px;
     * at a 125% display the font is rasterised at 18 px (105/157 px) while the
     * layout rounds to uiPx.  Date text draws inside date_w - FILE_COL_DATE_CHROME,
     * so FILE_COL_MIN_DATE / FILE_COL_FULL_DATE (94/136 total → 84/126
     * drawable) are the smallest widths that fit every quarter-step scale up
     * to 300%. */
    const int pad = 10;
    c.name_x = p.x + 50;
    const int avail = p.w - 50 - pad;
    int date_w = std::max(FILE_COL_MIN_DATE, g_file_col_date);
    int type_w = std::max(FILE_COL_MIN_TYPE, g_file_col_type);
    int size_w = std::max(FILE_COL_MIN_SIZE, g_file_col_size);
    int name_w = avail - date_w - type_w - size_w;
    if (name_w < FILE_COL_MIN_NAME) {
        int deficit = FILE_COL_MIN_NAME - name_w;
        auto take = [&](int &w, int floor_w) {
            const int d = std::min(deficit, std::max(0, w - floor_w));
            w -= d;
            deficit -= d;
        };
        take(date_w, FILE_COL_MIN_DATE);
        take(type_w, FILE_COL_MIN_TYPE);
        take(size_w, FILE_COL_MIN_SIZE);
        name_w = std::max(1, avail - date_w - type_w - size_w);
    }
    c.name_w = name_w;
    c.date_x = c.name_x + c.name_w;
    c.date_w = date_w;
    c.type_x = c.date_x + c.date_w;
    c.type_w = type_w;
    c.size_x = c.type_x + c.type_w;
    c.size_w = size_w;
    return c;
}

struct FileTaskCols {
    int name_x, name_w, status_x, status_w, size_x, size_w;
    int from_x, from_w, to_x, to_w;
};
static FileTaskCols fileTaskCols(const SDL_Rect &cols)
{
    FileTaskCols c{};
    const int w = cols.w;
    c.name_x = cols.x;
    c.name_w = w * 22 / 100;
    c.status_x = c.name_x + c.name_w;
    c.status_w = w * 14 / 100;
    c.size_x = c.status_x + c.status_w;
    c.size_w = w * 9 / 100;
    c.from_x = c.size_x + c.size_w + 12;
    c.from_w = w * 20 / 100;
    c.to_x = c.from_x + c.from_w;
    c.to_w = w * 20 / 100;
    return c;
}

static void fileDrawToolbar(SDL_Renderer *ren, const FileLayout &L, int side)
{
    const SDL_Rect box = L.pathBox[side];
    const bool editing = g_file_edit_side == side;
    drawRoundRect(ren, box, THEME.radius - 3,
                  editing ? THEME.inputBg : THEME.surfaceAlt,
                  editing ? THEME.primary : THEME.border);
    const FtListing &list = side == 0 ? g_file_local : g_file_remote;
    const std::string text =
        editing ? g_file_edit_text
                : (list.path.empty() ? (side == 0 ? "此电脑" : "对端位置")
                                     : list.path);
    const int maxW = box.w - 12;
    const int textY = box.y + (box.h - 14) / 2;
    if (editing) {
        const std::string shown = tailFitText(text, g_fontS, maxW);
        int tw = 0, th = 0;
        TTF_SizeUTF8(g_fontS, shown.c_str(), &tw, &th);
        if (g_file_edit_select_all && !shown.empty()) {
            const int w = std::min(maxW, uiCoord(tw));
            fillRoundRect(ren, SDL_Rect{box.x + 5, box.y + 3, w + 2,
                                        box.h - 6},
                          THEME.radius - 4, THEME.primaryTint);
        }
        drawText(ren, shown, box.x + 6, textY, THEME.text, g_fontS);
        if (((SDL_GetTicks() - g_file_edit_blink) / 500) % 2 == 0) {
            int cx = box.x + 6 + uiCoord(tw) + 1;
            if (cx > box.x + box.w - 6) cx = box.x + box.w - 6;
            fillRoundRect(ren, SDL_Rect{cx, box.y + 4, 1, box.h - 8}, 0,
                          THEME.text);
        }
    } else {
        drawText(ren, fitText(text, g_fontS, maxW), box.x + 6, textY,
                 list.path.empty() ? THEME.textDim : THEME.text, g_fontS);
    }
}

static void fileDrawListing(SDL_Renderer *ren, const FileLayout &L, int side,
                            int hot, int press)
{
    const bool remote = side != 0;
    const FtListing &list = fileListing(remote);
    const FileCols c = fileCols(L.panes[side]);
    /* 列被拖窄后日期自动改用短格式，类型列用短标签，避免裁出残缺字段。
     * 日期阈值直接比较实际交给 fitText 的可绘制宽度。 */
    const int date_draw_w = c.date_w - FILE_COL_DATE_CHROME;
    const bool date_compact =
        L.panes[side].w < 380 || date_draw_w < FILE_COL_FULL_DATE_DRAW;
    const bool type_compact = L.panes[side].w < 380 || c.type_w < 48;
    const SDL_Rect hdr = L.colHdr[side];
    const std::vector<int> vis = fileVisibleIndices(remote);
    const std::set<std::string> &marks = fileMarks(remote);
    const int scroll = fileScroll(remote);

    bool all = !vis.empty();
    for (int i : vis) {
        if (!marks.count(list.entries[(size_t)i].name)) {
            all = false;
            break;
        }
    }
    const int check_all_id = remote ? BTN_FILE_REMOTE_CHECKALL
                                    : BTN_FILE_LOCAL_CHECKALL;
    fileDrawCheck(ren, L.checkAll[side], all,
                  hot == check_all_id || press == check_all_id);
    drawTextV(ren, "名称", c.name_x, hdr.y + hdr.h / 2, THEME.textDim,
              g_fontS, ALIGN_LEFT);
    drawTextV(ren, "修改日期", c.date_x + FILE_COL_PAD, hdr.y + hdr.h / 2,
              THEME.textDim, g_fontS, ALIGN_LEFT);
    drawTextV(ren, "类型", c.type_x + FILE_COL_PAD, hdr.y + hdr.h / 2,
              THEME.textDim, g_fontS, ALIGN_LEFT);
    drawTextV(ren, "大小", L.panes[side].x + L.panes[side].w - 8,
              hdr.y + hdr.h / 2, THEME.textDim, g_fontS, ALIGN_RIGHT);
    /* 列分隔线同时是拖动把手；悬停/拖动时用主色加粗提示。 */
    const int col_bx[3] = {c.date_x, c.type_x, c.size_x};
    for (int i = 0; i < 3; ++i) {
        const bool active = g_file_col_hot == i && g_file_col_hot_side == side;
        const int lw = active ? 2 : 1;
        fillRoundRect(ren, {col_bx[i] - (active ? 1 : 0), hdr.y + 4,
                            lw, hdr.h - 8}, 0,
                      active ? THEME.accent : withAlpha(THEME.border, 0x60));
    }

    for (int slot = 0; slot < L.file_visible; ++slot) {
        const int idx = fileEntryAtSlot(remote, slot, scroll);
        if (idx < 0) break;
        const FtEntry &e = list.entries[(size_t)idx];
        const SDL_Rect row = L.rows[side][slot];
        const int row_id = (remote ? BTN_FILE_REMOTE_ROW_BASE
                                   : BTN_FILE_LOCAL_ROW_BASE) + slot;
        const int check_id = (remote ? BTN_FILE_REMOTE_CHECK_BASE
                                     : BTN_FILE_LOCAL_CHECK_BASE) + slot;
        if (idx == fileSel(remote))
            fillRoundRect(ren, row, THEME.radius - 3, THEME.primaryTint);
        else if (hot == row_id || press == row_id)
            fillRoundRect(ren, row, THEME.radius - 3,
                          press == row_id ? THEME.press : THEME.hover);
        fileDrawCheck(ren, L.checks[side][slot], marks.count(e.name) != 0,
                      hot == check_id || press == check_id);
        if (e.directory) {
            drawGlyph(ren, GLYPH_FOLDER, row.x + 32, row.y + row.h / 2, 16,
                      THEME.accent);
        } else {
            drawGlyph(ren, fileEntryGlyph(e), row.x + 32, row.y + row.h / 2, 16,
                      THEME.accent);
        }
        drawText(ren, fitText(e.name, g_fontS, c.name_w - 6), c.name_x,
                 row.y + 7, THEME.text, g_fontS);
        drawText(ren,
                 fitText(fileDateText(e.mtime, date_compact), g_fontS,
                         date_draw_w),
                 c.date_x + FILE_COL_PAD, row.y + 7, THEME.textDim, g_fontS);
        /* If an extension cannot fit, show 文件/目录 instead of an ellipsized
         * fragment; a clipped 文件夹 must never read as a plain file. */
        std::string type = fileTypeText(e, type_compact);
        if (fitText(type, g_fontS, c.type_w - FILE_COL_PAD - 2) != type)
            type = e.directory ? "目录" : "文件";
        drawText(ren, fitText(type, g_fontS, c.type_w - FILE_COL_PAD - 2),
                 c.type_x + FILE_COL_PAD, row.y + 7, THEME.textDim, g_fontS);
        drawTextV(ren,
                  fitText(e.directory ? "—" : fileSizeText(e.size), g_fontS,
                          c.size_w),
                  c.size_x + c.size_w, row.y + row.h / 2, THEME.textDim,
                  g_fontS, ALIGN_RIGHT);
    }
    if (vis.empty()) {
        const char *empty =
            remote && !fileRemoteReady()
                ? "连接后浏览对端文件"
                : ((remote ? g_file_remote_show_hidden
                           : g_file_local_show_hidden)
                       ? "此目录为空"
                       : "此目录没有可见项（隐藏项已隐藏）");
        drawTextIn(ren, empty,
                   SDL_Rect{L.panes[side].x + 12, L.panes[side].y + 100,
                            L.panes[side].w - 24, 40},
                   THEME.textDim, g_fontS, ALIGN_CENTER);
    }

    std::string foot;
    const int total = (int)vis.size();
    if (total > L.file_visible) {
        foot = std::to_string(scroll + 1) + "–" +
               std::to_string(std::min(total, scroll + L.file_visible)) + " / " +
               std::to_string(total) + " · 滚轮翻页";
    }
    if (list.truncated)
        foot += (foot.empty() ? "" : " · ") + std::string("仅显示前 1000 项");
    if (!(remote ? g_file_remote_show_hidden : g_file_local_show_hidden))
        foot += (foot.empty() ? "" : " · ") + std::string("隐藏项已隐藏");
    if (!foot.empty())
        drawText(ren, fitText(foot, g_fontS, L.foot[side].w),
                 L.foot[side].x, L.foot[side].y, THEME.textDim, g_fontS);
}

/* 设备名太长时先换用较小的粗体，尽量保留能区分机器的名称后缀。 */
static TTF_Font *fileDeviceFont(const std::string &text, int maxW)
{
    int w = 0, h = 0;
    TTF_SizeUTF8(g_fontB, text.c_str(), &w, &h);
    return uiCoord(w) <= maxW ? g_fontB : g_fontBS;
}

static void fileDrawDeviceRow(SDL_Renderer *ren, const FileLayout &L)
{
    const int cy = L.dev.y + L.dev.h / 2;
    /* 两侧的选择互相独立；已选数量紧跟对应设备，不把本机数量标到对端。 */
    for (int side = 0; side < 2; ++side) {
        const bool remote = side != 0;
        const int selected = fileSideSelectedFiles(remote);
        const int countW = selected ? 84 : 0;
        const std::string name = remote ? (!g_file_remote_name.empty() ? g_file_remote_name : g_file_name)
                                        : g_file_local_name;
        const auto &pane = L.panes[side];
        const int room = pane.w - L.send[side].w - 12 - 44 - countW;
        TTF_Font *font = fileDeviceFont(name, room);
        const std::string shown = fitText(name, font, room);
        int width = 0, height = 0;
        if (!shown.empty()) TTF_SizeUTF8(font, shown.c_str(), &width, &height);
        const int chipX = remote ? pane.x + pane.w - 36 : pane.x;
        fileDrawChip(ren, chipX, cy - 9, remote ? "远程" : "本机",
                     remote ? THEME.successTint : THEME.primaryTint,
                     remote ? THEME.onSuccessTint : THEME.onPrimaryTint);
        const int x = remote ? chipX - 8 : chipX + 44;
        drawTextV(ren, shown, x, cy, THEME.text, font, remote ? ALIGN_RIGHT : ALIGN_LEFT);
        if (selected) {
            const int gap = uiCoord(width) + 10;
            drawTextV(ren, "已选 " + std::to_string(selected), remote ? x - gap : x + gap,
                      cy, THEME.accent, g_fontS, remote ? ALIGN_RIGHT : ALIGN_LEFT);
        }
    }
}

static void fileDrawTasks(SDL_Renderer *ren, const FileLayout &L, int hot)
{
    drawCard(ren, L.card, CARD_R);
    drawTextIn(ren, "传输列表", L.cardHdr, THEME.text, g_fontBS, ALIGN_LEFT, 14);
    int tw = 0, th = 0;
    TTF_SizeUTF8(g_fontBS, "传输列表", &tw, &th);
    drawTextIn(ren, "已传输 " + std::to_string(g_file_done_count) + " 个文件",
               L.cardHdr, THEME.textDim, g_fontS, ALIGN_LEFT, 28 + uiCoord(tw));

    const FileTaskCols c = fileTaskCols(L.cardCols);
    if (g_file_tasks.empty()) {
        const int cy = (L.cardHdr.y + L.cardHdr.h + L.cardFooter.y) / 2;
        drawTextV(ren, "暂无传输任务", L.card.x + L.card.w / 2, cy, THEME.textDim, g_font, ALIGN_CENTER);
    } else {
        const int hy = L.cardCols.y + L.cardCols.h / 2;
        drawTextV(ren, "名称", c.name_x + 20, hy, THEME.textDim, g_fontS,
                  ALIGN_LEFT);
        drawTextV(ren, "状态", c.status_x, hy, THEME.textDim, g_fontS, ALIGN_LEFT);
        drawTextV(ren, "大小", c.size_x + c.size_w - 6, hy, THEME.textDim,
                  g_fontS, ALIGN_RIGHT);
        drawTextV(ren, "发送路径", c.from_x, hy, THEME.textDim, g_fontS,
                  ALIGN_LEFT);
        drawTextV(ren, "接收路径", c.to_x, hy, THEME.textDim, g_fontS, ALIGN_LEFT);
        drawTextV(ren, "操作", L.taskLoc[0].x, hy, THEME.textDim, g_fontS, ALIGN_LEFT);
    }

    for (int slot = 0; slot < L.task_visible; ++slot) {
        const int idx = g_file_task_scroll + slot;
        if (idx < 0 || idx >= (int)g_file_tasks.size()) break;
        const FileTask &t = g_file_tasks[(size_t)idx];
        const SDL_Rect row = L.taskRows[slot];
        if (idx == g_file_task_active)
            fillRoundRect(ren, row, THEME.radius - 3, THEME.primaryTint);
        drawRoundRect(ren, SDL_Rect{row.x + 2, row.y + 7, 12, 16}, 2,
                      THEME.surfaceAlt, THEME.border);
        drawText(ren, fitText(t.name, g_fontS, c.name_w - 24),
                 c.name_x + 20, row.y + 7, THEME.text, g_fontS);
        drawText(ren, fitText(fileTaskStatusText(t), g_fontS, c.status_w - 4),
                 c.status_x, row.y + 7, fileTaskColor(t), g_fontS);
        drawTextV(ren, fitText(fileSizeText(t.size), g_fontS, c.size_w - 6),
                  c.size_x + c.size_w - 6, row.y + row.h / 2, THEME.textDim,
                  g_fontS, ALIGN_RIGHT);
        const bool from_remote = !t.upload;
        const bool to_remote = t.upload;
        int px = c.from_x;
        fileDrawChip(ren, px, row.y + 4, from_remote ? "远程" : "本机",
                     from_remote ? THEME.successTint : THEME.surfaceAlt,
                     from_remote ? THEME.onSuccessTint : THEME.textDim);
        px += 36 + 4;
        drawText(ren,
                 fitText(t.source_dir.empty() ? "全部位置" : t.source_dir,
                         g_fontS, c.from_w - 44),
                 px, row.y + 7, THEME.textDim, g_fontS);
        px = c.to_x;
        fileDrawChip(ren, px, row.y + 4, to_remote ? "远程" : "本机",
                     to_remote ? THEME.successTint : THEME.surfaceAlt,
                     to_remote ? THEME.onSuccessTint : THEME.textDim);
        px += 36 + 4;
        drawText(ren,
                 fitText(t.dest_dir.empty() ? "全部位置" : t.dest_dir,
                         g_fontS, c.to_w - 44),
                 px, row.y + 7, THEME.textDim, g_fontS);
    }

    const SDL_Rect f = L.cardFooter;
    const int msgW = f.w - 150;
    if (g_file_task_active >= 0 &&
        g_file_task_active < (int)g_file_tasks.size()) {
        const FileTask &t = g_file_tasks[(size_t)g_file_task_active];
        const int pct = t.total
            ? (int)std::min<uint64_t>(100, t.bytes * 100 / t.total) : 0;
        std::string line = (t.upload ? "发送 " : "接收 ") + t.name + " · " +
                           std::to_string(pct) + "% · " +
                           fileSizeText(t.bytes);
        if (t.total) line += " / " + fileSizeText(t.total);
        drawText(ren, fitText(line, g_fontS, msgW), f.x + 14, f.y + 3,
                 THEME.text, g_fontS);
        const SDL_Rect bar{f.x + 14, f.y + 21, msgW, 3};
        fillRoundRect(ren, bar, 2, THEME.surfaceAlt);
        if (pct > 0) {
            const SDL_Rect fill{bar.x, bar.y, bar.w * pct / 100, bar.h};
            fillRoundRect(ren, fill, 2, THEME.primary);
        }
    } else {
        const std::string &line = g_file_message;
        drawTextV(ren, fitText(line, g_fontS, msgW), f.x + 14, f.y + f.h / 2,
                  g_file_state == FT_CLIENT_ERROR ? THEME.danger : THEME.textDim, g_fontS);
    }
}

static void drawFilePage(SDL_Renderer *ren, const FileLayout &L, int hot,
                         int press, bool detached)
{
    drawTextV(ren, "文件传输", L.title.x, L.title.y + L.title.h / 2,
              THEME.text, g_fontB, ALIGN_LEFT);
    int tw = 0, th = 0;
    TTF_SizeUTF8(g_fontB, "文件传输", &tw, &th);
    const int dot_x = L.title.x + uiCoord(tw) + 18;
    const int cy = L.title.y + L.title.h / 2;
    setColor(ren, fileStateColor());
    fillCircle(ren, dot_x, cy, 4);
    drawTextV(ren, fitText(fileStateText(), g_fontS, 150), dot_x + 10, cy, fileStateColor(), g_fontS);
    const char *hint = nullptr;
    switch (hot) {
    case BTN_FILE_LOCAL_NEWDIR: case BTN_FILE_REMOTE_NEWDIR: hint = "新建文件夹"; break;
    case BTN_FILE_LOCAL_HIDDEN: case BTN_FILE_REMOTE_HIDDEN:
        hint = (hot == BTN_FILE_LOCAL_HIDDEN ? g_file_local_show_hidden : g_file_remote_show_hidden)
             ? "隐藏系统隐藏项" : "显示系统隐藏项";
        break;
    case BTN_FILE_LOCAL_ROOTS: case BTN_FILE_REMOTE_ROOTS: hint = "查看所有磁盘和位置"; break;
    case BTN_FILE_PAUSE: hint = "暂停队列，当前文件会继续传输"; break;
    case BTN_FILE_BACK: hint = "返回会断开文件连接并清除队列"; break;
    default: break;
    }
    if (hint) drawTextV(ren, hint, L.backMain.x - 16, cy, THEME.accent, g_fontS, ALIGN_RIGHT);

    fileDrawDeviceRow(ren, L);
    for (int side = 0; side < 2; ++side) {
        drawCard(ren, L.panes[side], CARD_R);
        fileDrawToolbar(ren, L, side);
        fileDrawListing(ren, L, side, hot, press);
    }
    fileDrawTasks(ren, L, hot);
    /* 拖动条：位于目录面板与传输列表之间的空档，可上下拉动分配高度。 */
    const bool split_active = g_file_drag == FILE_DRAG_SPLIT || g_file_split_hot;
    const int gw = split_active ? 64 : 44;
    const int gh = 4;
    fillRoundRect(ren, {L.split.x + (L.split.w - gw) / 2,
                        L.split.y + (L.split.h - gh) / 2, gw, gh}, gh / 2,
                  split_active ? THEME.accent : THEME.border);
}

/* ── file page resize handles (splitter + column dividers) ─────────────── */
static bool fileSplitAt(const FileLayout &L, int x, int y)
{
    return x >= L.split.x && x < L.split.x + L.split.w &&
           y >= L.split.y && y < L.split.y + L.split.h;
}

static int fileColumnBoundaryAt(const FileLayout &L, int x, int y, int &side)
{
    for (int s = 0; s < 2; ++s) {
        const SDL_Rect &hdr = L.colHdr[s];
        if (y < hdr.y || y >= hdr.y + hdr.h) continue;
        const FileCols c = fileCols(L.panes[s]);
        const int bx[3] = {c.date_x, c.type_x, c.size_x};
        for (int i = 0; i < 3; ++i)
            if (std::abs(x - bx[i]) <= 4) { side = s; return i; }
    }
    return -1;
}

static bool fileBeginResize(const FileLayout &L, bool detached, Uint32 win_id,
                            int x, int y)
{
    if (fileSplitAt(L, x, y)) {
        int lo = 0, hi = 0;
        fileSplitBounds(fileCanvas(detached), lo, hi);
        g_file_drag = FILE_DRAG_SPLIT;
        g_file_drag_win = win_id;
        g_file_drag_detached = detached;
        g_file_drag_y0 = y;
        g_file_drag_extra0 = std::clamp(g_file_split_extra, lo, hi);
        g_file_split_hot = true;
        g_file_col_hot = -1;
        g_file_col_hot_side = -1;
        SDL_CaptureMouse(SDL_TRUE);
        g_ui_dirty = true;
        return true;
    }
    int side = -1;
    const int boundary = fileColumnBoundaryAt(L, x, y, side);
    if (boundary >= 0) {
        const FileCols c = fileCols(L.panes[side]);
        g_file_drag = FILE_DRAG_COL;
        g_file_drag_win = win_id;
        g_file_drag_detached = detached;
        g_file_drag_x0 = x;
        g_file_drag_col_boundary = boundary;
        g_file_drag_col_side = side;
        g_file_drag_col_w0[0] = c.name_w;
        g_file_drag_col_w0[1] = c.date_w;
        g_file_drag_col_w0[2] = c.type_w;
        g_file_drag_col_w0[3] = c.size_w;
        g_file_col_hot = boundary;
        g_file_col_hot_side = side;
        g_file_split_hot = false;
        SDL_CaptureMouse(SDL_TRUE);
        g_ui_dirty = true;
        return true;
    }
    return false;
}

static void fileUpdateDrag(int mx, int my)
{
    if (g_file_drag == FILE_DRAG_SPLIT) {
        int lo = 0, hi = 0;
        const SDL_Rect c = fileCanvas(g_file_drag_detached);
        fileSplitBounds(c, lo, hi);
        g_file_split_extra = std::clamp(g_file_drag_extra0 + (my - g_file_drag_y0),
                                        lo, hi);
        fileClampPaneScrolls();
        g_ui_dirty = true;
        return;
    }
    if (g_file_drag != FILE_DRAG_COL) return;
    static const int floors[4] = {FILE_COL_MIN_NAME, FILE_COL_MIN_DATE,
                                  FILE_COL_MIN_TYPE, FILE_COL_MIN_SIZE};
    int w[4] = {g_file_drag_col_w0[0], g_file_drag_col_w0[1],
                g_file_drag_col_w0[2], g_file_drag_col_w0[3]};
    const int boundary = g_file_drag_col_boundary;
    const int delta = mx - g_file_drag_x0;
    if (delta > 0) {
        /* 向右拉宽左列：依次从右侧相邻列借空间，直到各自下限。 */
        int remain = delta, moved = 0;
        for (int j = boundary + 1; j < 4 && remain > 0; ++j) {
            const int avail = std::max(0, w[j] - floors[j]);
            const int d = std::min(avail, remain);
            w[j] -= d;
            remain -= d;
            moved += d;
        }
        w[boundary] += moved;
    } else if (delta < 0) {
        /* 向左收窄左列：让出的宽度先给紧邻的右列。 */
        const int d = std::min(-delta, std::max(0, w[boundary] - floors[boundary]));
        w[boundary] -= d;
        w[boundary + 1] += d;
    }
    g_file_col_date = w[1];
    g_file_col_type = w[2];
    g_file_col_size = w[3];
    g_ui_dirty = true;
}

static void fileEndDrag()
{
    if (g_file_drag == FILE_DRAG_NONE) return;
    g_file_drag = FILE_DRAG_NONE;
    g_file_drag_win = 0;
    g_file_split_hot = false;
    g_file_col_hot = -1;
    g_file_col_hot_side = -1;
    SDL_CaptureMouse(SDL_FALSE);
    g_ui_dirty = true;
}

enum FileCursorKind { FILE_CUR_DEFAULT = 0, FILE_CUR_VERTICAL, FILE_CUR_HORIZONTAL };
static SDL_Cursor *g_file_cur_v = nullptr;
static SDL_Cursor *g_file_cur_h = nullptr;
static int         g_file_cur_kind = -1;

static void fileSetCursorKind(int kind)
{
    if (kind == g_file_cur_kind) return;
    g_file_cur_kind = kind;
    SDL_Cursor *cur = SDL_GetDefaultCursor();
    if (kind == FILE_CUR_VERTICAL) {
        if (!g_file_cur_v)
            g_file_cur_v = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_SIZENS);
        if (g_file_cur_v) cur = g_file_cur_v;
    } else if (kind == FILE_CUR_HORIZONTAL) {
        if (!g_file_cur_h)
            g_file_cur_h = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_SIZEWE);
        if (g_file_cur_h) cur = g_file_cur_h;
    }
    if (cur) SDL_SetCursor(cur);
}

/* 两块屏幕截取同一幅风景。每种配色只生成一次，之后和图标共用纹理缓存。
 * 山脊按像素覆盖率混色，保证在小屏幕和非整数缩放下也没有锯齿。 */
static SDL_Texture *landscapeTexture(SDL_Renderer *ren)
{
    const auto &p = THEME.landscape;
    long long key;
    const int sky = (p.sky.r << 16) | (p.sky.g << 8) | p.sky.b;
    if (auto *tex = maskCacheGet(ren, MK_SCENE, sky, 0, key)) return tex;

    constexpr int w = 640, h = 240;
    SDL_Surface *image = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_RGBA32);
    if (!image) return nullptr;
    auto mix = [](SDL_Color a, SDL_Color b, double t) {
        t = std::clamp(t, 0.0, 1.0);
        auto blend = [t](int u, int v) { return (Uint8)(u + (v - u) * t + 0.5); };
        return SDL_Color{blend(a.r, b.r), blend(a.g, b.g), blend(a.b, b.b), 255};
    };
    for (int x = 0; x < w; ++x) {
        const double ridge = 134 + 23 * std::sin(x * .018) + 6 * std::cos(x * .042);
        const double hills = 161 - 35 * std::cos(x * .015) + 7 * std::sin(x * .028);
        const double front = 194 + 30 * std::sin(x * .017) - 18 * std::cos(x * .009);
        for (int y = 0; y < h; ++y) {
            SDL_Color color = mix(p.sky, p.haze, y / 144.0);
            if (std::abs(x - 485) <= 28 && std::abs(y - 80) <= 28)
                color = mix(color, p.sun, 28.0 - std::hypot(x - 485, y - 80));
            color = mix(color, p.ridge, (y - ridge + 1) / 2);
            color = mix(color, p.hills, (y - hills + 1) / 2);
            color = mix(color, p.foreground, (y - front + 1) / 2);
            auto *row = (Uint8 *)image->pixels + y * image->pitch;
            std::memcpy(row + 4 * x, &color, 4);
        }
    }
    return maskCachePut(ren, key, image, true);
}

static void drawConnectArt(SDL_Renderer *ren, int x, int y)
{
    const auto &p = THEME.landscape;
    auto *scene = landscapeTexture(ren);
    auto screen = [&](SDL_Rect dst, SDL_Rect src) {
        fillRoundRect(ren, dst, 8, p.frame);
        if (scene) {
            const SDL_Rect inset{dst.x + 5, dst.y + 5, dst.w - 10, dst.h - 10};
            SDL_RenderCopy(ren, scene, &src, &inset);
        }
    };
    /* 无线波纹和两块屏幕的落影。 */
    for (int r : {48, 59, 70}) drawRing(ren, x + 158, y + 78, r, THEME.accentSoft);
    for (SDL_Point pt : {SDL_Point{6, 42}, {60, 28}, {302, 48}, {297, 116}}) {
        fillRoundRect(ren, {x + pt.x - 4, y + pt.y - 1, 10, 2}, 1, p.stand);
        fillRoundRect(ren, {x + pt.x, y + pt.y - 5, 2, 10}, 1, p.stand);
    }
    fillRoundRect(ren, {x - 4, y + 130, 266, 6}, 3, THEME.accentSoft);
    fillRoundRect(ren, {x + 180, y + 104, 26, 26}, 3, p.stand);
    fillRoundRect(ren, {x + 154, y + 127, 78, 5}, 2, p.frame);
    screen({x + 104, y + 20, 178, 96}, {262, 0, 378, 198});
    screen({x + 14, y + 58, 126, 74}, {0, 34, 307, 170});
    fillRoundRect(ren, {x + 3, y + 127, 148, 7}, 4, p.stand);
    fillRoundRect(ren, {x + 61, y + 127, 32, 3}, 1, p.frame);
}

static void drawDeviceIcon(SDL_Renderer *ren, const SDL_Rect &row, bool active)
{
    const int cy = row.y + row.h / 2;
    fillRoundRect(ren, {row.x + 10, cy - 18, 36, 36}, 10, THEME.primaryTint);
    drawGlyph(ren, GLYPH_MONITOR, row.x + 28, cy, 18, THEME.onPrimaryTint);
    if (active) {
        setColor(ren, THEME.surface);
        fillCircle(ren, row.x + 43, cy + 13, 6);
        setColor(ren, THEME.success);
        fillCircle(ren, row.x + 43, cy + 13, 4);
    }
}

static void drawPreference(SDL_Renderer *ren, const SDL_Rect &r, int id, const char *label,
                           bool on, bool enabled = true)
{
    if (enabled && (g_hot == id || g_press == id))
        fillRoundRect(ren, {r.x - 8, r.y, r.w + 16, r.h}, THEME.radius, THEME.hover);
    const int cy = r.y + r.h / 2;
    drawTextV(ren, label, r.x, cy, enabled ? THEME.text : THEME.textDim, g_font);
    if (enabled) drawToggle(ren, {r.x + r.w - 44, cy - 12, 44, 24}, on);
    else drawTextV(ren, "不支持", r.x + r.w, cy, THEME.textDim, g_fontS, ALIGN_RIGHT);
}

/* 分类栏只显示短状态，详细的告警和更新进度留给右侧。 */
static std::string settingsSummary(SettingsCategory category)
{
    const auto &cfg = g_cfg_edit;
    switch (category) {
    case SettingsCategory::Security:
        return recvStateLabel(g_recv_state.load());
    case SettingsCategory::Quality:
        return (cfg.codec == "auto" ? "自动" : codecDisplay(cfg.codec)) +
               "  ·  " + std::to_string(cfg.fps_limit) + " fps";
    case SettingsCategory::Sharing:
        return cfg.clipboard_sync ? "剪切板同步开启" : "剪切板同步关闭";
    case SettingsCategory::Startup:
        return cfg.auto_receive ? "启动时自动接收" : "启动时不接收";
    case SettingsCategory::Updates:
        if (g_frame_update.state == UpdateState::Checking) return "检查中…";
        if (g_frame_update.state == UpdateState::Downloading) return "下载中…";
        if (g_frame_update.state == UpdateState::Downloaded) return "待安装";
        if (homeHasNotice()) return "有新版本";
        return "v" MIVARA_VERSION;
    }
    return {};
}

static void drawSettingsMenu(SDL_Renderer *ren)
{
    const int height = kSettingsCount * SET_MENU_H + 2 * SET_MENU_PAD + SET_MENU_GAP;
    drawCard(ren, {BODY_X, SET_CARD_Y, SET_MENU_W, height}, CARD_R);
    for (int i = 0; i < kSettingsCount; ++i) {
        const auto &section = kSettingsSections[i];
        const SDL_Rect row = settingsMenuRow(i);
        const int cy = row.y + row.h / 2;
        const bool selected = section.category == g_settings_category;
        if (i == kConnectionSections)
            drawHairline(ren, row.x + 12, row.y - SET_MENU_GAP / 2, row.w - 24, 1, THEME.border);
        if (selected || g_hot == section.id || g_press == section.id)
            fillRoundRect(ren, row, THEME.radius, g_press == section.id ? THEME.press :
                          selected ? THEME.primaryTint : THEME.surfaceAlt);
        const SDL_Color ink = selected ? THEME.onPrimaryTint : THEME.text;
        drawGlyph(ren, section.glyph, row.x + 26, cy, 18, selected ? ink : THEME.textDim);
        drawTextV(ren, section.title, row.x + 48, cy - 11, ink, selected ? g_fontBS : g_font);
        drawTextV(ren, settingsSummary(section.category), row.x + 48, cy + 12, THEME.textDim, g_fontS);
        if (sectionDirty(section.category)) {
            setColor(ren, THEME.warning);
            fillCircle(ren, row.x + row.w - 14, cy - 11, 4);
        }
    }
}

static void drawSettingsPreferences(SDL_Renderer *ren)
{
    const bool sharing = g_settings_category == SettingsCategory::Sharing;
    for (int i = 0; i < 2; ++i) {
        const int y = SET_GROUP_Y(i);
        drawCard(ren, {SET_PANE_X, y, SET_PANE_W, SET_GROUP_H}, CARD_R);
        const char *title = sharing ? (i ? "拼接时拖拽文件" : "文件传输") : (i ? "诊断" : "启动");
        drawTextV(ren, title, SET_LIST_X, y + 29, THEME.text, g_fontBS);
        drawHairline(ren, SET_LIST_X, y + 101, SET_LIST_W, 1, THEME.border);
    }
    if (sharing) {
        drawCard(ren, {SET_PANE_X, SET_GROUP_Y(2), SET_PANE_W, 80}, CARD_R);
    }
}

static void drawSettingsHeader(SDL_Renderer *ren)
{
    drawTextV(ren, "设置", BODY_X, SET_TITLE_Y, THEME.text, g_fontB);
    const bool dirty = settingsDirty();
    const int right = BODY_R - (dirty ? 72 : 0);
    if (dirty)
        drawTextV(ren, "未保存", BODY_R, SET_TITLE_Y, THEME.warning, g_fontS, ALIGN_RIGHT);
    if (!g_status_note.empty())
        drawTextV(ren, fitText(g_status_note, g_fontS, right - BODY_X - 90), right, SET_TITLE_Y,
                  statusToneColor(), g_fontS, ALIGN_RIGHT);
}

static void drawReceiveBar(SDL_Renderer *ren)
{
    const RecvView rv = recvView();
    const int y = homeRecvBarY();
    const int cy = y + RECV_BAR_H / 2;
    const int left = BODY_X + PAD;
    const SDL_Color state = recvStateColor(rv.state);
    drawCard(ren, {BODY_X, y, BODY_W, RECV_BAR_H + (g_recv_details_open ? RECV_DETAILS_H : 0)}, CARD_R);
    setColor(ren, withAlpha(state, 30));
    fillCircle(ren, left + 12, cy, 10);
    setColor(ren, state);
    fillCircle(ren, left + 12, cy, 5);
    const bool ready = rv.state == RSV_WAITING || rv.state == RSV_STREAMING || rv.state == RSV_AUTH;
    const std::string issue = ready ? recvServicesIssue(rv.services) : "";
    const bool explain = !issue.empty() && rv.state == RSV_WAITING;
    const std::string detail = explain ? issue : recvStateDetail(rv);
    const int titleY = detail.empty() ? cy : cy - 11;
    drawTextV(ren, "本机接收", left + 36, titleY, THEME.text, g_fontBS);
    drawTextV(ren, recvStateLabel(rv.state), left + 116, titleY, state, g_font);
    if (!issue.empty() && !explain)
        drawTextV(ren, "部分服务异常", left + 204, titleY, THEME.warning, g_fontS);
    if (!detail.empty())
        drawTextV(ren, fitText(detail, g_fontS, RECV_IP_X - left - 56), left + 36, cy + 11,
                  rv.state == RSV_FAILED ? THEME.danger : explain || rv.state == RSV_WAITING ? THEME.warning : THEME.textDim,
                  g_fontS);
    drawTextV(ren, "本机 IPv4", RECV_IP_X, cy - 11, THEME.textDim, g_fontS);
    drawTextV(ren, g_local_ip.empty() ? "暂无可用地址" : g_local_ip, RECV_IP_X, cy + 11,
              g_local_ip.empty() ? THEME.textDim : THEME.text, g_fontS);
    if (!g_recv_details_open) return;

    const int top = RECV_INFO_Y;
    drawHairline(ren, left, top, BODY_W - 2 * PAD, 1, THEME.border);
    drawTextV(ren, std::string("授权方式：") + receivePolicyName(rv), left, top + 25,
              rv.policy == "open" || rv.error == "auth_config" ? THEME.warning : THEME.text, g_fontBS);
    drawTextV(ren, "画面和文件均未加密", left + 222, top + 25, THEME.textDim, g_fontS);
    /* 端口信息来自现有状态快照，不做新探测。未确认、不适用和启动失败分开显示。 */
    auto service = [&](int col, int row, const char *name, const RecvServiceState &svc) {
        const int x = left + col * 194, sy = top + 58 + row * 27;
        const int st = (g_receiver.active || svc.state == 1) ? svc.state : -1;
        const char *label = st == 0 ? "正常" : st == 1 ? "异常" : st == 2 ? "不适用" :
                            g_receiver.active ? "未确认" : "未启动";
        drawTextV(ren, std::string(name) + "  " + std::to_string(svc.port), x, sy, THEME.text, g_fontS);
        drawTextV(ren, label, x + 106, sy, st == 1 ? THEME.danger : st == 0 ? THEME.success : THEME.textDim,
                  g_fontS);
    };
    service(0, 0, "画面", {ready ? 0 : rv.state == RSV_FAILED ? 1 : -1, 17081, {}});
    service(1, 0, "拼接", rv.services.kvm);
    service(2, 0, "文件传输", rv.services.files);
    service(0, 1, "端口管理", rv.services.ports);
    service(1, 1, "文件投放", rv.services.drop);
    service(2, 1, "剪切板", rv.services.clip);
    drawTextV(ren, "设备发现  UDP 11900", left + 582, top + 58, THEME.textDim, g_fontS);
    if (!issue.empty()) drawTextV(ren, "异常原因见日志", left + 582, top + 85, THEME.warning, g_fontS);
}

static void drawHomeHistory(SDL_Renderer *ren)
{
    const int y = homeHistCardY();
    const int n = std::min(homeHistVisible(), (int)g_hist.size() - g_hist_scroll);
    const int h = g_hist.empty() ? 124
                                 : HIST_HEADER_H + n * HIST_ROW_H + HIST_FOOT_H;
    drawCard(ren, {BODY_X, y, BODY_W, h}, CARD_R);
    const int titleY = y + HIST_HEADER_H / 2;
    drawTextV(ren, "最近连接", BODY_X + PAD, titleY, THEME.text, g_fontBS);
    if (g_hist.empty()) {
        drawTextV(ren, "暂无连接记录", CONTENT_CX, y + 76, THEME.textDim, g_font, ALIGN_CENTER);
        return;
    }
    const SDL_Rect count{BODY_X + PAD + 74, y + 13, 30, 20};
    fillRoundRect(ren, count, 10, THEME.surfaceAlt);
    drawTextIn(ren, std::to_string(g_hist.size()), count, THEME.textDim, g_fontS, ALIGN_CENTER);
    for (int i = 0; i < n; ++i) {
        const int idx = i + g_hist_scroll;
        const auto &e = g_hist[idx];
        const int id = BTN_HIST_BASE + idx * 10;
        const SDL_Rect row = rcHistRow(i);
        const int cy = row.y + row.h / 2;
        const int mode = sendModeFromKey(e.mode);
        const bool current = g_send_phase == SP_LIVE && !g_stitch_reconnecting &&
                             streamTargetIsCurrent(e.ip, e.port, g_child_mode);
        if (i > 0) drawHairline(ren, HIST_NAME_X, row.y, BODY_R - PAD - HIST_NAME_X, 1, THEME.border);
        if (g_hot == id)
            fillRoundRect(ren, {row.x, row.y, HIST_BTN_X - 8 - row.x, row.h}, THEME.radius,
                          g_press == id ? THEME.press : THEME.hover);
        drawDeviceIcon(ren, row, current);
        const bool named = !e.name.empty() && e.name != e.ip;
        const std::string address = e.ip + (e.port == 17081 ? "" : ":" + std::to_string(e.port));
        const std::string name = named ? truncateUtf8(e.name, 48) : address;
        drawTextV(ren, fitText(name, g_fontBS, HIST_TEXT_W), HIST_NAME_X, cy - 11,
                  g_hot == id ? THEME.accent : THEME.text, g_fontBS);
        const std::string sub = (named ? address + "  ·  " : "") +
            (current ? "正在" : "上次") + sendModeLabel(current ? g_child_mode : mode) + "  ·  " +
            relTime(e.last_used_unix);
        drawTextV(ren, fitText(sub, g_fontS, HIST_TEXT_W), HIST_NAME_X, cy + 11,
                  current ? THEME.success : THEME.textDim, g_fontS);
        if (g_sender.active && g_hot >= id && g_hot <= id + 3) {
            const int target = g_hot == id ? mode : g_hot - id - 1;
            if (!streamTargetIsCurrent(e.ip, e.port, target))
                drawTextV(ren, "将替换当前会话", BODY_X + 144, titleY, THEME.warning, g_fontS);
        }
    }
    drawPager((int)g_hist.size(), g_hist_scroll, homeHistVisible());
}

static void renderScreen(int mousex, int mousey)
{
    (void)mousex; (void)mousey;
    setColor(g_ren, THEME.bg);
    SDL_RenderClear(g_ren);

    const int cx = CONTENT_CX;
    drawHeader();
    drawSidebar();

    switch (g_screen) {
    case SCR_HOME: {
        if (homeHasNotice()) {
            const auto &ui = g_frame_update;
            const bool done = ui.state == UpdateState::Downloaded;
            const SDL_Rect r{BODY_X, HOME_BAND_Y, BODY_W, HOME_BAND_H};
            const SDL_Color fg = done ? THEME.onSuccessTint : THEME.onPrimaryTint;
            fillRoundRect(g_ren, r, THEME.radius, done ? THEME.successTint : THEME.primaryTint);
            if (g_hot == BTN_UPD_NOTICE || g_press == BTN_UPD_NOTICE)
                fillRoundRect(g_ren, r, THEME.radius, withAlpha(fg, 16));
            const std::string note = !ui.installable ? "（需手动下载）" : ui.stale ? "（无法刷新）" : "";
            const std::string msg = done ? ("新版本 " + ui.remote_tag + " 已下载 · 前往设置安装")
                                         : ("发现新版本 " + ui.remote_tag + note + " · 前往设置更新");
            drawTextIn(g_ren, fitText(msg, g_fontBS, BODY_W - 32), r, fg, g_fontBS, ALIGN_CENTER);
        }
        const SDL_Rect card{BODY_X, homeCardY(), BODY_W, homeCardH()};
        if (homeSessionCard()) {
            drawCard(g_ren, card, CARD_R);
            drawHomeSessionCard(g_ren, card);
        } else {
            fillRoundRect(g_ren, card, CARD_R, THEME.primaryTint);
            drawTextV(g_ren, "连接其他设备", HOME_CONNECT_X, card.y + 48, THEME.text, g_fontL);
            drawConnectArt(g_ren, BODY_R - 366, card.y);
        }

        drawReceiveBar(g_ren);
        drawHomeHistory(g_ren);
        const bool repeated = homeSenderFailed() && !g_sender_fail_reason.empty() &&
                              (g_status_note == g_sender_fail_reason ||
                               g_status_note == "连接失败：" + g_sender_fail_reason);
        if (!repeated && !g_status_note.empty())
            drawTextV(g_ren, fitText(g_status_note, g_fontS, BODY_W - 278), BODY_X, PAGER_Y,
                      statusToneColor(), g_fontS);
        break;
    }

    case SCR_SEARCHING: {
        /* 沿用搜索中的 10 fps 重绘节奏，只改变固定半径波纹的透明度。 */
        const int pulse = (int)(SDL_GetTicks() / 100 % 18);
        for (int i = 0; i < 3; ++i) {
            const int phase = (pulse + 18 - i * 6) % 18;
            drawRing(g_ren, cx, 285, 38 + i * 16, withAlpha(THEME.accent, 118 - phase * 6));
        }
        fillRoundRect(g_ren, {cx - 25, 260, 50, 50}, 15, THEME.primaryTint);
        drawGlyph(g_ren, GLYPH_SEARCH, cx, 285, 26, THEME.accent);
        drawTextV(g_ren, "正在搜索设备", cx, 396, THEME.text, g_fontL, ALIGN_CENTER);
        break;
    }

    case SCR_FOUND: {
        const int total = (int)g_devices.size();
        const int n = std::min(total - g_found_scroll, FOUND_VISIBLE);
        const int titleX = BODY_X + SEARCH_BACK_W + 20;
        const int titleY = TITLE_Y + SEARCH_BUTTON_H / 2;
        drawTextV(g_ren, "选择设备", titleX, titleY, THEME.text, g_fontB);
        if (g_searching)
            drawTextV(g_ren, "搜索中…", titleX + 104, titleY, THEME.textDim, g_font);
        if (n) drawCard(g_ren, {BODY_X, FOUND_ROW_Y0 - 6, BODY_W, n * FOUND_ROW_H + 12}, CARD_R);
        for (int i = 0; i < n; ++i) {
            const SDL_Rect row = rcFoundRow(i);
            const int cy = row.y + row.h / 2;
            if (i) drawHairline(g_ren, HIST_NAME_X, row.y, BODY_R - PAD - HIST_NAME_X, 1, THEME.border);
            drawDeviceIcon(g_ren, row, true);
            const auto &dev = g_devices[g_found_scroll + i];
            const bool named = !dev.name.empty() && dev.name != dev.ip_address;
            const std::string name = named ? truncateUtf8(dev.name, 48) : dev.ip_address;
            const int textW = DEV_BTN_X - HIST_NAME_X - 16;
            drawTextV(g_ren, fitText(name, g_fontBS, textW), HIST_NAME_X, cy - 12, THEME.text, g_fontBS);
            const std::string desc = named ? dev.toString() : "端口 " + std::to_string(dev.tcp_port);
            drawTextV(g_ren, fitText(desc, g_fontS, textW), HIST_NAME_X, cy + 12, THEME.textDim, g_fontS);
        }
        drawPager(total, g_found_scroll, FOUND_VISIBLE);
        if (!g_status_note.empty())
            drawTextV(g_ren, fitText(g_status_note, g_fontS, BODY_W), BODY_X,
                      FOUND_ROW_Y0 + n * FOUND_ROW_H + 30, statusToneColor(), g_fontS);
        break;
    }

    case SCR_NOT_FOUND: {
        fillRoundRect(g_ren, {cx - 40, 230, 80, 80}, 24, THEME.warningTint);
        glyphWarning(g_ren, cx, 267, 38, THEME.onWarningTint, THEME.warningTint);
        drawText(g_ren, "未找到可用设备", cx, 328, THEME.text, g_fontL, true);
        drawTextV(g_ren, g_status_note.empty() ? "请确认对方已开启接收，且在同一局域网" :
                      fitText(g_status_note, g_font, BODY_W), cx, 395,
                  g_status_note.empty() ? THEME.textDim : THEME.danger, g_font, ALIGN_CENTER);
        break;
    }

    case SCR_MANUAL_IP: {
        drawCard(g_ren, {cx - 244, 204, 488, 292}, CARD_R);
        drawTextV(g_ren, "接收端 IPv4 地址", MANUAL_BOX_X, 258, THEME.text, g_fontB);
        const SDL_Rect box{MANUAL_BOX_X, MANUAL_BOX_Y, MANUAL_BOX_W, MANUAL_BOX_H};
        drawRoundRect(g_ren, box, THEME.radius, THEME.inputBg,
                      g_manual_field_error ? THEME.danger : THEME.accent);
        const bool empty = g_manual_ip.empty();
        drawTextIn(g_ren, empty ? "例如 192.168.1.105" : g_manual_ip, box,
                   empty ? THEME.textDim : THEME.text, g_font, ALIGN_LEFT, 16);
        if (topModal() == MODAL_NONE) {
            int width = 0, height = 0;
            if (!empty) TTF_SizeUTF8(g_font, g_manual_ip.c_str(), &width, &height);
            fillRoundRect(g_ren, {box.x + (empty ? 13 : 18) + uiCoord(width), box.y + 17, 2, 22},
                          1, THEME.accent);
        }
        if (!g_status_note.empty())
            drawTextV(g_ren, fitText(g_status_note, g_fontS, MANUAL_BOX_W), MANUAL_BOX_X,
                      380, statusToneColor(), g_fontS);
        break;
    }

    case SCR_FILES: {
        drawFilePage(g_ren, fileLayout(fileCanvas(false)), g_hot, g_press,
                     false);
        break;
    }

    case SCR_SETTINGS: {
        drawSettingsHeader(g_ren);
        drawSettingsMenu(g_ren);
        switch (g_settings_category) {
        case SettingsCategory::Startup:
        case SettingsCategory::Sharing:
            drawSettingsPreferences(g_ren);
            break;
        case SettingsCategory::Updates: {
            drawCard(g_ren, {SET_PANE_X, SET_CARD_Y + SET_UPD_H + 16, SET_PANE_W, 80}, CARD_R);
            const SDL_Rect card{SET_PANE_X, SET_CARD_Y, SET_PANE_W, SET_UPD_H};
            drawCard(g_ren, card, CARD_R);
            drawTextV(g_ren, "软件更新", SET_LIST_X, card.y + 28, THEME.text, g_fontBS);
            const UpdateInfo &ui = g_frame_update;
            SDL_Color col = THEME.textDim;
            const auto txt = updateStatusText(ui, col);
            drawTextV(g_ren, fitText(txt, g_fontS, SET_LIST_W), SET_LIST_X, card.y + 60, col, g_fontS);
            if (ui.state == UpdateState::Downloading) {
                int p = updateProgress();
                p = p < 0 ? 0 : (p > 100 ? 100 : p);
                const SDL_Rect bar{SET_LIST_X, card.y + 79, SET_LIST_W, 5};
                fillRoundRect(g_ren, bar, 2, THEME.surfaceAlt);
                if (p > 0) {
                    const SDL_Rect fill{bar.x, bar.y, bar.w * p / 100, bar.h};
                    fillRoundRect(g_ren, fill, 2, THEME.primary);
                }
            }
            break;
        }
        case SettingsCategory::Quality: {
            drawCard(g_ren, {SET_PANE_X, SET_CARD_Y, SET_PANE_W, SET_ENCODE_H}, CARD_R);
            drawCard(g_ren, {SET_PANE_X, SET_TRANSFER_Y, SET_PANE_W, SET_TRANSFER_H}, CARD_R);
            drawTextV(g_ren, "画质与编码", SET_LIST_X, SET_CARD_Y + 28, THEME.text, g_fontBS);
            drawTextV(g_ren, "编码方式", SET_LIST_X, SET_GRID_Y0 + 17, THEME.text, g_font);
            const SDL_Rect help{SET_HELP_X, SET_HELP_Y, SET_HELP_W, SET_HELP_W};
            setColor(g_ren, g_press == BTN_SET_QUALITY_HELP ? THEME.press :
                            g_hot == BTN_SET_QUALITY_HELP ? THEME.hover : THEME.surfaceAlt);
            fillCircle(g_ren, help.x + help.w / 2, help.y + help.h / 2, SET_HELP_W / 2);
            drawTextIn(g_ren, "?", help, THEME.accent, g_fontBS, ALIGN_CENTER);
            const bool fixed = g_cfg_edit.bitrate_kbps != 0;
            const char *labels[] = {"画质 (CRF)", "帧率上限", "码率"};
            const std::string values[] = {
                fixed ? "由码率控制" : std::to_string(g_cfg_edit.quality),
                std::to_string(g_cfg_edit.fps_limit) + " fps",
                fixed ? std::to_string(g_cfg_edit.bitrate_kbps) + " kbps" : "质量模式"
            };
            for (int i = 0; i < 3; ++i) {
                const SDL_Rect box{SET_VALUE_X, SET_ROW_Y(i), SET_VAL_W, 32};
                drawTextV(g_ren, labels[i], SET_LIST_X, box.y + 16, THEME.text, g_font);
                fillRoundRect(g_ren, box, THEME.radius - 3, THEME.surfaceAlt);
                drawTextIn(g_ren, values[i], box, THEME.text, g_fontS, ALIGN_CENTER);
            }
            drawTextV(g_ren, "传输", SET_LIST_X, SET_TRANSFER_Y + 28, THEME.text, g_fontBS);
            drawPreference(g_ren, {SET_LIST_X, SET_TOGGLE_Y0, SET_LIST_W, SET_PREF_H}, BTN_SET_HW,
                           "硬件加速", g_cfg_edit.hw_accel != 0);
            drawTextV(g_ren, "缩放", SET_LIST_X, SET_STREAM_Y(1) + 16, THEME.text, g_font);
            drawTextV(g_ren, "色度", SET_LIST_X, SET_STREAM_Y(2) + 16, THEME.text, g_font);
            if (g_cfg_edit.chroma == "444" && (g_cfg_edit.hw_accel || g_cfg_edit.codec == "av1"))
                drawTextV(g_ren, "4:4:4 需使用 H.264 / H.265 软件编码", SET_LIST_X,
                          SET_TRANSFER_Y + 188, THEME.warning, g_fontS);
            break;
        }
        case SettingsCategory::Security:
            {
                const SDL_Rect card{SET_PANE_X, SET_CARD_Y, SET_PANE_W, SEC_SWITCH_H};
                drawCard(g_ren, card, CARD_R);
                drawText(g_ren, "本次接收", SET_LIST_X, card.y + 16, THEME.text, g_fontBS);
                const RecvView rv = recvView();
                drawTextV(g_ren, recvStateLabel(rv.state), SET_LIST_X + 84, card.y + 27,
                          recvStateColor(rv.state), g_fontS);
                if (rv.state == RSV_FAILED)
                    drawTextV(g_ren, fitText(recvStateDetail(rv), g_fontS, SET_LIST_W - 184),
                              SET_LIST_X + 168, card.y + 27, THEME.danger, g_fontS);
                drawPreference(g_ren, {SET_LIST_X, SEC_TOGGLE_Y, SET_LIST_W, SET_PREF_H},
                               BTN_SET_ALLOW_RECV, "允许其他设备连接到此电脑", receiveRunning());
                drawTextV(g_ren, "立即生效", SET_LIST_R - 64, SEC_TOGGLE_Y + SET_PREF_H / 2,
                          THEME.textDim, g_fontS, ALIGN_RIGHT);
            }

            {
                const SDL_Rect card{SET_PANE_X, SEC_AUTH_Y, SET_PANE_W, SEC_AUTH_H};
                drawCard(g_ren, card, CARD_R);
                drawText(g_ren, "连接授权方式", SET_LIST_X, card.y + 18,
                         THEME.text, g_fontBS);

                static const char *kPolicy[3] = {
                    "允许任意连接",
                    "仅允许密码连接",
                    "每次手动授权（推荐）"};
                const int cur = (g_cfg_edit.auth_mode == "open")     ? 0
                                : (g_cfg_edit.auth_mode == "password") ? 1
                                                                       : 2;
                for (int i = 0; i < 3; i++) {
                    const int y = SEC_POLICY_Y(i);
                    const SDL_Rect row{SET_LIST_X, y, SET_LIST_W, 38};
                    if (cur == i || g_hot == kAuthModeBtn[i])
                        fillRoundRect(g_ren, row, THEME.radius, cur == i ? THEME.primaryTint : THEME.hover);
                    setColor(g_ren, cur == i ? THEME.accent : THEME.border);
                    fillCircle(g_ren, SEC_POLICY_X, y + 19, 7);
                    setColor(g_ren, cur == i ? THEME.primaryTint : THEME.surface);
                    fillCircle(g_ren, SEC_POLICY_X, y + 19, cur == i ? 3 : 5);
                    drawTextV(g_ren, kPolicy[i], SEC_POLICY_X + 20, y + 19,
                              cur == i ? THEME.accent : THEME.text, g_font);
                }

                const bool havePw = !g_cfg_edit.auth_hash.empty();
                drawTextV(g_ren, "连接密码", SET_LIST_X + 4, SEC_PW_ROW_Y + 6, THEME.text, g_font);
                drawTextV(g_ren, havePw ? "已设置" : "未设置", SET_LIST_X + 92, SEC_PW_ROW_Y + 6,
                          cur == 1 && !havePw ? THEME.warning : THEME.textDim, g_fontS);
                drawTextV(g_ren, cur == 0 ? "任何设备无需验证即可接入，仅限可信网络" : "画面和文件均未加密",
                          SET_LIST_X + 4, SEC_PW_ROW_Y + 46, cur == 0 ? THEME.danger : THEME.textDim, g_fontS);
            }
            break;
        }
        for (const auto &pref : kPreferences) {
            if (pref.category != g_settings_category) continue;
            const auto r = pref.rect();
            const bool on = g_cfg_edit.*(pref.value) != 0;
            drawPreference(g_ren, r, pref.id, pref.label, on, pref.enabled());
            if (on && pref.id == BTN_SET_FILEXFER_ACCEPT && g_cfg_edit.auth_mode == "open")
                drawTextV(g_ren, "无需验证即可读写本机文件", r.x + r.w - 64, r.y + r.h / 2,
                          THEME.warning, g_fontS, ALIGN_RIGHT);
            if (on && pref.id == BTN_SET_CLIPBOARD)
                drawTextV(g_ren, "复制的文件会自动传到对端", r.x + r.w - 64, r.y + r.h / 2,
                          THEME.textDim, g_fontS, ALIGN_RIGHT);
        }

        if (g_sender.active) {
            const bool stitch = g_child_mode == SEND_STITCH;
            const bool restart = stitch ? g_cfg_edit.file_drop_send != g_cfg.file_drop_send :
                g_cfg.show_status_console && buildSetpLine(g_cfg_edit, g_live_params).size() > 4;
            if (restart)
                drawTextV(g_ren, stitch ? "保存后将重新连接拼接" : "保存后将重启发送端",
                          BODY_X + 164, SET_ACT_Y + SET_ACT_H / 2, THEME.warning, g_fontS);
        }
        break;
    }
    }

    for (size_t i = 0; i < g_modal_button_begin && i < g_buttons.size(); i++)
        drawButton(g_ren, g_buttons[i]);

    if (homeHasNotice()) {
        setColor(g_ren, g_frame_update.state == UpdateState::Downloaded ? THEME.success
                                                                       : THEME.danger);
        fillCircle(g_ren, NAV_ITEM_X + NAV_ITEM_W - 10, NAV_SET_Y + 10, 4);
    }

    switch (topModal()) {
    case MODAL_AUTH:
    case MODAL_PW:
    case MODAL_SETPW:
    case MODAL_HISTORY:
    case MODAL_DISCARD:
        drawAuthDialogs(g_ren);
        break;
    default:
        break;
    }
    for (size_t i = g_modal_button_begin; i < g_buttons.size(); i++)
        drawButton(g_ren, g_buttons[i]);

    SDL_RenderPresent(g_ren);
}

/* ── button actions ──────────────────────────────────────────────────────── */
/** Hand the verified installer over and quit on success.
 * Windows launches Setup; Linux starts a detached helper that waits for this
 * process to exit, installs the verified package (apt-get via pkexec, or the
 * bundle's install.sh) and relaunches Mivara. Quitting first is what lets the
 * update replace the running binary.
 * Launch FIRST and quit only on success: if the hand-over fails the user keeps
 * the running session and simply clicks 立即安装 again. On success the normal
 * exit path is what stops the children (the Ctrl+C path detaches the virtual
 * display) while the installer runs, so the app binary is released before the
 * installer replaces it. */
static void startInstall()
{
    UpdateInfo ui = updateGetInfo();
    if (ui.state != UpdateState::Downloaded) return;
    if (g_upd_installing) return;                /* one hand-over, ever */
    g_upd_installing = true;
    if (updateLaunchInstaller()) {
        logPush("[gui] 已启动安装程序，Mivara 退出");
        requestQuit(true);       /* Setup already waited for a free binary */
    } else {
        logPush("[gui] 启动安装程序失败");
        g_upd_installing = false;                /* allow a retry */
    }
}

/* ── 画质与编码 help page ─────────────────────────────────────────────────
 * docs/help/quality.html ships with the app (the Windows installer and both
 * Linux packages copy docs/ wholesale). Install layouts differ, so probe the
 * known locations relative to the executable:
 *   dev / Windows / portable bundle
 *       <root>/bin/app(.exe)         → <root>/docs/help/quality.html
 *   Linux install.sh
 *       <prefix>/lib/mivara/bin/app  → <prefix>/share/doc/mivara/docs/help/quality.html
 *   Linux .deb
 *       /usr/lib/mivara/app          → /usr/share/doc/mivara/docs/help/quality.html
 * MIVARA_HELP_PAGE overrides the probe (tests / unusual layouts). */
static std::string qualityHelpPath()
{
    const char *override = std::getenv("MIVARA_HELP_PAGE");
    if (override && *override) {
        FILE *f = std::fopen(override, "rb");
        if (f) { std::fclose(f); return override; }
    }
    static const char *kRel[] = {
        "/../docs/help/quality.html",
        "/../../docs/help/quality.html",
        "/../../share/doc/mivara/docs/help/quality.html",
        "/../../../share/doc/mivara/docs/help/quality.html",
    };
    const std::string dir = exeDir();
    for (const char *rel : kRel) {
        const std::string p = dir + rel;
        FILE *f = std::fopen(p.c_str(), "rb");
        if (!f) continue;
        std::fclose(f);
        return p;
    }
    return std::string();
}

/* Open a local file with the user's default handler. The GUI runs elevated
 * (requireAdministrator), so Windows hands off through explorer.exe: launching
 * the browser directly would give it the admin token. Mirrors
 * updateOpenReleasePage(). */
static bool openLocalPath(const std::string &path)
{
#ifdef _WIN32
    wchar_t windir[MAX_PATH] = {};
    if (!GetWindowsDirectoryW(windir, MAX_PATH) || !windir[0]) return false;
    /* exeDir() (GetModuleFileNameA) and getenv() hand us narrow strings in
     * the process ANSI code page, not UTF-8; converting them as UTF-8 would
     * fail for a non-ASCII install path. */
    const int n = MultiByteToWideChar(CP_ACP, 0, path.c_str(),
                                      (int)path.size(), nullptr, 0);
    if (n <= 0) return false;
    std::wstring wpath(n, L'\0');
    MultiByteToWideChar(CP_ACP, 0, path.c_str(), (int)path.size(),
                        &wpath[0], n);
    /* Resolve our '..' segments and normalise separators before handing the
     * path to explorer's command-line parser. */
    wchar_t full[MAX_PATH] = {};
    const DWORD len = GetFullPathNameW(wpath.c_str(), MAX_PATH, full, nullptr);
    if (len == 0 || len >= MAX_PATH) return false;
    const std::wstring explorer = std::wstring(windir) + L"\\explorer.exe";
    const std::wstring args = L"\"" + std::wstring(full) + L"\"";
    HINSTANCE r = ShellExecuteW(nullptr, L"open", explorer.c_str(),
                                args.c_str(), nullptr, SW_SHOWNORMAL);
    return (INT_PTR)r > 32;
#else
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        execlp("xdg-open", "xdg-open", path.c_str(), (char *)nullptr);
        execlp("open", "open", path.c_str(), (char *)nullptr);
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return false;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
#endif
}

/** Open the shipped 画质与编码 explainer in the default browser. */
static void openQualityHelp()
{
    const std::string path = qualityHelpPath();
    if (path.empty()) {
        g_status_note = "找不到帮助页面 docs/help/quality.html，请重新安装完整程序";
        g_status_tone = StatusTone::Error;
        return;
    }
    if (!openLocalPath(path)) {
        g_status_note = "无法打开帮助页面，请手动查看 docs/help/quality.html";
        g_status_tone = StatusTone::Error;
        return;
    }
    g_status_note = "已在浏览器中打开「画质与编码」说明";
    g_status_tone = StatusTone::Info;
}

/* 只接受完整的 IPv4，避免把地址加端口、网址或多行剪贴板拼成另一个地址。 */
static void pasteManualAddress()
{
    char *text = SDL_GetClipboardText();
    std::string ip = text ? text : "";
    SDL_free(text);
    const size_t first = ip.find_first_not_of(" \t\r\n");
    if (first != std::string::npos)
        ip = ip.substr(first, ip.find_last_not_of(" \t\r\n") - first + 1);
    if (!validIPv4Address(ip)) {
        g_status_note = "请粘贴不含端口的 IPv4 地址";
        g_status_tone = StatusTone::Error;
        g_manual_field_error = true;
        return;
    }
    cancelManualProbeOnEdit();
    g_manual_ip = ip;
    g_manual_field_error = false;
    g_status_note.clear();
}

static void onButton(int id, bool file_window = false)
{
    /* Exactly one modal owns the input — the same one buildButtons() rendered
     * and renderScreen() painted. A lower dialog stays open but inert. The
     * detached file window has no main-window dialogs of its own. */
    if (!file_window) switch (topModal()) {
    case MODAL_AUTH:
        if (id == BTN_AUTH_ALLOW)      answerAuthAsk(true);
        else if (id == BTN_AUTH_DENY)  answerAuthAsk(false);
        return;
    case MODAL_PW:
        if (id == BTN_PW_CONNECT)      submitPassword();
        else if (id == BTN_PW_CANCEL)  closePasswordAsk(true);
        else if (id == BTN_PW_SHOW)    g_pw_ask.show = !g_pw_ask.show;
        return;
    case MODAL_SETPW:
        if (id == BTN_SETPW_OK)            submitSetPassword();
        else if (id == BTN_SETPW_CANCEL)   closeSetPwAsk();
        else if (id == BTN_SETPW_SHOW)     g_set_pw.show = !g_set_pw.show;
        return;
    case MODAL_HISTORY:
        if (id == BTN_HIST_CANCEL) g_history_confirm = false;
        if (id == BTN_HIST_CONFIRM) {
            const bool all = g_pending_remove.ip.empty();
            bool failed = false;
            if (all) {
                historyClear();
                g_hist = historyLoad();
                failed = !g_hist.empty();
            } else {
                /* 确认期间可能有新会话写入（无 dev_id 的旧行被吸收并补上
                 * dev_id，或同一 dev_id 的地址被刷新），按稳定键重新定位目标。 */
                const std::string want_ip = g_pending_remove.ip;
                const int want_port = g_pending_remove.port;
                const std::string want_dev = g_pending_remove.dev_id;
                const std::vector<HistEntry> cur = historyLoad();
                std::string ip = want_ip, dev = want_dev;
                int port = want_port;
                bool found = false;
                for (const HistEntry &e : cur) {
                    const bool hit = !want_dev.empty()
                        ? e.dev_id == want_dev
                        : (e.ip == want_ip && e.port == want_port &&
                           e.dev_id.empty());
                    if (hit) {
                        ip = e.ip;
                        port = e.port;
                        dev = e.dev_id;
                        found = true;
                        break;
                    }
                }
                if (found) {
                    failed = !historyDelete(ip, port, dev);
                    g_hist = historyLoad();
                    if (!failed) {
                        /* 写盘失败时 historyDelete 仍返回 true，再核对一次磁盘结果。 */
                        const auto still = [&](const HistEntry &e) {
                            return dev.empty()
                                ? (e.ip == ip && e.port == port &&
                                   e.dev_id.empty())
                                : e.dev_id == dev;
                        };
                        failed = std::any_of(g_hist.begin(), g_hist.end(), still);
                    }
                } else {
                    /* 行已被删除或合并，无需再删。 */
                    g_hist = historyLoad();
                }
            }
            g_status_note = failed ? "未能移除记录，请检查历史文件的写入权限" : "";
            g_status_tone = failed ? StatusTone::Error : StatusTone::Info;
            g_history_confirm = false;
            scrollDeviceList(0);
        }
        return;
    case MODAL_DISCARD:
        if (id == BTN_DISCARD_KEEP) {
            g_discard_open = false;
        } else if (id == BTN_DISCARD_CONFIRM) {
            g_discard_open = false;
            cancelSettings(g_discard_to_home);
        }
        return;
    default:
        break;
    }
    if (g_screen == SCR_SETTINGS && !file_window) {
        for (const auto &section : kSettingsSections) {
            if (id == section.id) {
                if (section.category != g_settings_category) selectSettingsCategory(section.category);
                return;
            }
        }
        for (const auto &pref : kPreferences) {
            if (pref.category != g_settings_category || id != pref.id || !pref.enabled()) continue;
            auto &value = g_cfg_edit.*(pref.value);
            value = !value;
            g_status_note.clear();
            g_status_tone = StatusTone::Info;
            if (id == BTN_SET_LOGWIN) {
                if (value) openLogWindow();
                else closeLogWindow();
            }
            return;
        }
    }
    /* 在主页直接切换拼接方向。 */
    if (id >= BTN_STITCH_SWITCH_BASE && id < BTN_STITCH_SWITCH_BASE + 4) {
        const int side = id - BTN_STITCH_SWITCH_BASE;
        const std::string key = kStitchSideKey[side];
        /* Persist this peer's direction immediately (keyed by its dev_id, or
         * ip:port before an id is known) so the next connection to it starts
         * on the same edge; g_cfg.stitch_side stays the default for unseen
         * devices, and other peers keep their own choices. */
        g_stitch_launch_side = side;
        if (!g_last_ip.empty())
            stitchSideSet(g_last_dev_id, g_last_ip, g_last_port, key);
        if (sendToChild(g_sender, std::string("STITCH|side=") + key)) {
            g_status_note = std::string("拼接方向：") + kStitchSideLabel[side];
        } else if (g_child_mode == SEND_STITCH && g_sender.active) {
            /* Classic console mode has no stdin pipe, so the only way to move
             * the edge is to restart the controller — a new TCP connection,
             * so the target shows its consent dialog again. Say so instead of
             * claiming the switch is already live. */
            const std::string ip = g_last_ip, nm = g_last_name;
            const std::string did = g_last_dev_id;
            const int port = g_last_port;
            stopSender();
            if (launchStream(ip, port, SEND_STITCH, nm, did))
                g_status_note = std::string("已按新方向重连：") +
                                kStitchSideLabel[side] + "（对方需再次确认）";
        } else {
            g_status_note = "切换失败：发送进程无响应";
        }
        return;
    }

    if (id >= BTN_SET_CODEC_BASE && id < BTN_SET_CODEC_BASE + 4) {
        const char *ids[] = {"auto", "h264", "h265", "av1"};
        g_cfg_edit.codec = ids[id - BTN_SET_CODEC_BASE];
        return;
    }
    if (id >= BTN_SET_SCALE_BASE && id < BTN_SET_SCALE_BASE + 3) {
        const int vals[] = {100, 75, 50};
        g_cfg_edit.scale_percent = vals[id - BTN_SET_SCALE_BASE];
        return;
    }
    if (id >= BTN_SET_CHROMA_BASE && id < BTN_SET_CHROMA_BASE + 2) {
        const char *vals[] = {"420", "444"};
        g_cfg_edit.chroma = vals[id - BTN_SET_CHROMA_BASE];
        return;
    }
    /* appearance: the header switcher ids land here */
    for (int i = 0; i < kThemeIdCount; i++) {
        if (kThemeIds[i].id != id) continue;
        const ThemeMode picked = kThemeIds[i].mode;
        themeSetMode(picked);
        /* Persist immediately: the header switcher is available on every
         * screen, so requiring 保存设置 would make it look broken elsewhere.
         * 忽略此版本 is also immediate; 日志窗口 is a preview until saved. */
        g_cfg.theme = themeModeKey(picked);
        g_cfg_edit.theme = g_cfg.theme;
        configSave(g_cfg);
        return;
    }

    switch (id) {
    case BTN_NAV_HOME:
        if (g_screen == SCR_MANUAL_IP) {
            cancelManualProbeOnEdit();
            SDL_StopTextInput();
            g_manual_field_error = false;
            g_status_note.clear();
        }
        if (g_searching) cancelSearch();
        /* A detached page owns its own window; navigating the main window must
         * not end that session. */
        if (g_file_open && !g_file_detached) closeFileTransfer();
        if (g_screen == SCR_SETTINGS) requestLeaveSettings(true);
        else                          setScreen(SCR_HOME);
        break;
    case BTN_NAV_SETTINGS:
        if (g_screen == SCR_MANUAL_IP) {
            cancelManualProbeOnEdit();
            SDL_StopTextInput();
        }
        if (g_file_open && !g_file_detached) closeFileTransfer();
        if (g_screen != SCR_SETTINGS) openSettings();
        break;
    case BTN_HOME_CONNECT:
    case BTN_FOUND_RESEARCH:
    case BTN_NF_CONTINUE:
        startSearch();
        break;
    case BTN_HOME_RECV_START:
        launchReceiver();
        break;
    case BTN_HOME_RECV_DETAIL:
        g_recv_details_open = !g_recv_details_open;
        break;
    case BTN_RECV_COPY_IP:
        if (!g_local_ip.empty()) {
            g_copy_ok = SDL_SetClipboardText(g_local_ip.c_str()) == 0;
            g_copy_until = SDL_GetTicks() + 1800;
        }
        break;
    case BTN_HOME_RECEIVE_STOP:
        stopReceiver();
        break;
    case BTN_HOME_SENDER_STOP:
        stopSender();
        g_status_note = std::string("已停止") + g_child_label;
        g_status_tone = StatusTone::Info;
        setScreen(SCR_HOME);
        break;
    case BTN_HOME_SESSION_LOG:
        toggleLogWindow();
        break;
    case BTN_HOME_SESSION_RETRY:
        /* Retry re-resolves the peer's remembered stitch direction. */
        launchStream(g_last_ip, g_last_port, g_child_mode, g_last_name,
                     g_last_dev_id);
        break;
    case BTN_HOME_SESSION_DISMISS:
        /* Return to the connect card; searching must stay reachable after a
         * failed attempt. */
        g_send_phase = SP_IDLE;
        g_auth_wait_note.clear();
        g_sender_fail_reason.clear();
        g_status_note.clear();
        g_status_tone = StatusTone::Info;
        break;

    case BTN_RECV_LOG:
        toggleLogWindow();
        break;

    case BTN_SEARCH_HOME:
        cancelSearch();
        g_status_note.clear();
        setScreen(SCR_HOME);
        break;

    case BTN_PAGE_PREV:
    case BTN_PAGE_NEXT:
        scrollDeviceList(id == BTN_PAGE_PREV ? -1 : 1, true);
        break;
    case BTN_FOUND_MANUAL:
    case BTN_NF_MANUAL:
        g_manual_origin = g_screen == SCR_FOUND || g_screen == SCR_NOT_FOUND ? g_screen : SCR_HOME;
        g_manual_ip.clear();
        g_manual_field_error = false;
        g_status_note.clear();
        SDL_StartTextInput();
        setScreen(SCR_MANUAL_IP);
        break;

    case BTN_MANUAL_PASTE:
        pasteManualAddress();
        break;
    case BTN_MANUAL_CONNECT: {
        std::string ip = g_manual_ip;
        if (ip.empty()) {
            g_manual_field_error = true;
            g_status_note = "请输入 IPv4 地址";
            g_status_tone = StatusTone::Error;
            break;
        }
        if (!validIPv4Address(ip)) {
            g_manual_field_error = true;
            g_status_note = "请输入有效的 IPv4 地址，例如 192.168.1.105";
            g_status_tone = StatusTone::Error;
            break;
        }
        cancelPendingProbe();
        g_manual_field_error = false;
        auto job = std::make_shared<ProbeJob>();
        job->kind = ProbeJobKind::ManualIp;
        job->ip = ip;
        job->probe_port = 17081;
        g_status_note = "正在检测连接…";
        g_status_tone = StatusTone::Info;
        logPush("[gui] probing manual IP " + ip + ":17081");
        startProbeJob(job);
        break;
    }
    case BTN_MANUAL_BACK:
        cancelPendingProbe();
        SDL_StopTextInput();
        g_manual_field_error = false;
        g_status_note.clear();
        g_status_tone = StatusTone::Info;
        setScreen(g_manual_origin);
        break;

    /* settings */
    case BTN_SET_QUALITY_HELP:
        openQualityHelp();
        break;
    case BTN_SET_HW:
        g_cfg_edit.hw_accel = !g_cfg_edit.hw_accel;
        break;
    case BTN_SET_QUALITY_DEC:
        g_cfg_edit.quality = std::max(0, g_cfg_edit.quality - 1);
        break;
    case BTN_SET_QUALITY_INC:
        g_cfg_edit.quality = std::min(51, g_cfg_edit.quality + 1);
        break;
    case BTN_SET_FPS_DEC:
        g_cfg_edit.fps_limit = std::max(1, g_cfg_edit.fps_limit - 5);
        break;
    case BTN_SET_FPS_INC:
        g_cfg_edit.fps_limit = std::min(240, g_cfg_edit.fps_limit + 5);
        break;
    case BTN_SET_BITRATE_DEC:
        g_cfg_edit.bitrate_kbps = std::max(0, g_cfg_edit.bitrate_kbps - 1000);
        break;
    case BTN_SET_BITRATE_INC:
        g_cfg_edit.bitrate_kbps = std::min(100000, g_cfg_edit.bitrate_kbps + 1000);
        break;
    case BTN_SET_ALLOW_RECV: {
        /* The switch is the live run state: start/stop now, and stay on this
         * settings page. 保存设置 later only reloads the policy of a running
         * receiver; it never starts or stops one. */
        const Screen keep = g_screen;
        const Screen keep_session = g_session_screen;
        if (receiveRunning()) stopReceiver();
        else                  launchReceiver();
        g_screen = keep;
        g_session_screen = keep_session;
        break;
    }
    case BTN_SET_POLICY_OPEN:
    case BTN_SET_POLICY_PASSWORD:
    case BTN_SET_POLICY_MANUAL: {
        const int idx = id - BTN_SET_POLICY_OPEN;
        g_cfg_edit.auth_mode = kAuthModeKey[idx];
        g_status_note.clear();
        g_status_tone = StatusTone::Info;
        /* 密码 mode without a record is not a usable policy: open the editor
         * now rather than letting 保存设置 fail later. */
        if (idx == 1 && g_cfg_edit.auth_hash.empty()) openSetPwAsk();
        break;
    }
    case BTN_SET_PW_EDIT:
        openSetPwAsk();
        break;
    case BTN_HOME_RECV_SETTINGS:
        openSettings(SettingsCategory::Security);
        break;
    case BTN_SET_UPD_IGNORE: {
        UpdateInfo ui = updateGetInfo();
        if (ui.state == UpdateState::Available) {
            if (updateIsIgnored(ui)) {
                g_cfg.ignored_version.clear();
                logPush("[gui] 已取消忽略 " + ui.remote_tag);
            } else {
                g_cfg.ignored_version = ui.remote_tag;
                logPush("[gui] 已忽略版本 " + ui.remote_tag);
            }
            configSave(g_cfg);   /* immediate side effect (cf. BTN_SET_LOGWIN) */
        }
        break;
    }
    case BTN_SET_UPD_CHECK:
        updateCheckStart();          /* no-op while a check/download is running */
        break;
    case BTN_SET_UPD_DL:
        updateDownloadStart();       /* Available, or 重试 after a failed download */
        break;
    case BTN_SET_UPD_CANCEL:
        updateDownloadCancel();
        break;
    case BTN_SET_UPD_INSTALL:
        startInstall();
        break;
    case BTN_SET_UPD_PAGE:
        if (!updateOpenReleasePage()) logPush("[gui] 打开浏览器失败");
        break;
    case BTN_UPD_NOTICE:
        openSettings(SettingsCategory::Updates);
        break;
    case BTN_HDR_UPDATE: {
        UpdateInfo ui = updateGetInfo();
        if (ui.state == UpdateState::Available) {
            if (!updateDownloadSupported() || !ui.installable) {
                /* macOS, a missing platform asset, or a display-only stale
                 * result: the browser is the only safe action. */
                if (!updateOpenReleasePage()) logPush("[gui] 打开浏览器失败");
                break;
            }
            /* One click buys the whole run: download, then hand over to Setup
             * as soon as it verifies. Only a live session stops it — quitting
             * would kill that session — and then the button just turns green
             * and waits for a second click. */
            if (updateDownloadStart()) {
                g_upd_auto_install = true;
                logPush("[gui] 开始下载更新 " + ui.remote_tag);
            }
        } else if (ui.state == UpdateState::Downloaded) {
            startInstall();
        }
        /* Downloading: deliberately inert — a stray click must not cancel a
         * download that is already running (取消下载 lives in the 更新 card). */
        break;
    }
    case BTN_HDR_MINIMIZE:
        SDL_MinimizeWindow(g_win);
        break;
    case BTN_HDR_CLOSE:
        requestWindowClose();
        break;
    case BTN_SET_OK: {
        if (g_screen != SCR_SETTINGS || (!settingsDirty() && !g_settings_retry)) break;
        /* 仅允许密码连接 is only a policy when a usable KDF record exists.
         * Refusing here keeps a half-configured receiver from either rejecting
         * every peer or (on an older build) degrading to 任意连接. */
        if (g_cfg_edit.auth_mode == "password") {
            uint8_t salt[16], hash[32];
            std::string why;
            const bool ok =
                mivaraHexDecode(g_cfg_edit.auth_salt, salt, sizeof(salt)) &&
                mivaraHexDecode(g_cfg_edit.auth_hash, hash, sizeof(hash)) &&
                mivaraAuthRecordUsable(hash, salt,
                                       (uint32_t)g_cfg_edit.auth_iter, &why);
            if (!ok) {
                selectSettingsCategory(SettingsCategory::Security);
                g_status_note = "请先设置连接密码，再启用「仅允许密码连接」";
                g_status_tone = StatusTone::Error;
                break;
            }
        }
        const int want = g_cfg_edit.auto_start ? 1 : 0;
        const int had = g_cfg.auto_start ? 1 : 0;
        /* Update metadata is runtime state, not a user setting: preserve it
         * across the working-copy commit (else the 24h throttle and the
         * ignored-version filter would be silently reset on every save). */
        AppConfig next = g_cfg_edit;
        /* 拼接的拖拽发送开关只在会话启动时协商（见下方重连分支），先记住
         * 本次保存是否改变了它；g_cfg 马上要被新值覆盖。 */
        const bool stitch_drop_changed =
            next.file_drop_send != g_cfg.file_drop_send;
        next.last_update_check = g_cfg.last_update_check;
        next.last_update_ok = g_cfg.last_update_ok;
        next.last_update_fail = g_cfg.last_update_fail;
        next.last_update_remote = g_cfg.last_update_remote;
        next.last_seen_update_version = g_cfg.last_seen_update_version;
        next.ignored_version = g_cfg.ignored_version;
        next.tray_hint_shown = g_cfg.tray_hint_shown;
        if (!configSave(next)) {
            g_status_note = "无法写入配置文件，修改尚未保存；请检查目录权限后重试";
            g_status_tone = StatusTone::Error;
            break;
        }
        g_cfg = next;
        updateSetProxy(g_cfg.update_proxy);   /* no-op unless config.ini changed */
        g_status_note.clear();
        g_status_tone = StatusTone::Success;
        /* 授权方式：保存设置只做策略热更新。接收的启动/停止由「允许其他设备连接」
         * 开关立即完成，这里绝不隐式启动或停止服务；已建立的会话不受影响。 */
        {
            std::lock_guard<std::mutex> lk(g_recv_mtx);
            g_recv_policy = g_cfg.auth_mode;
        }
        bool reloadFailed = false;
        if (g_receiver.active) {
            if (!sendToChild(g_receiver, "RX|reload")) {
                noteReceiverControlFailure("接收策略热更新");
                reloadFailed = true;
            }
        }
        /* 剪切板同步 is live on both sides: the receiver re-reads config.ini
         * from RX|reload above, and a running sender gets the switch over
         * stdin (it reconnects/closes the 17088 link within one poll tick). */
        if (g_sender.active &&
            !sendToChild(g_sender, std::string("CLIP|enabled=") +
                                       (g_cfg.clipboard_sync ? "1" : "0")) &&
            g_status_note.empty()) {
            g_status_note = "剪切板开关将在下次连接时生效";
        }
        /* Re-register whenever auto_start is on so a moved exe path stays
         * current; drop the task when it was just switched off. Verify the
         * result against Task Scheduler and, when it differs, write the real
         * state back so the switch never claims logon will do something it
         * will not. */
        if (want != had || want == 1) {
            const bool now = applyAutoStart(want);
            if (now != (want != 0)) {
                g_cfg.auto_start = now ? 1 : 0;
                g_cfg_edit.auto_start = g_cfg.auto_start;
                if (!configSave(g_cfg)) {
                    g_status_note += "；实际状态无法写入配置";
                    reloadFailed = true;
                }
#ifdef _WIN32
                g_status_note = want ? "开机自启动注册失败（计划任务）"
                                     : "开机自启动取消失败（计划任务）";
#else
                g_status_note = "开机自启动目前仅支持 Windows";
#endif
                reloadFailed = true;   /* keep this note below */
            } else if (!reloadFailed) {
                g_status_note.clear();
            }
        }
        /* Live-apply transfer params to a running sender session. A stitch
         * child has no encoder and does not read SETP lines, so applying to
         * it would only report a change that never happens. */
        if (g_sender.active && g_child_mode != SEND_STITCH) {
            std::string setp = buildSetpLine(g_cfg, g_live_params);
            if (setp.size() > 4) {           /* something actually changed */
#ifdef _WIN32
                const bool have_stdin = (g_sender.stdin_write != nullptr);
#else
                const bool have_stdin = (g_sender.stdin_fd >= 0);
#endif
                if (have_stdin) {
                    if (sendToChild(g_sender, setp)) {
                        g_live_params = g_cfg;
                        g_status_note = "参数已更新";
                    } else {
                        g_status_note = "参数未生效：发送进程无响应";
                        reloadFailed = true;
                    }
                } else {
                    /* Console-mode child has no stdin channel – restart the
                     * session with the new params instead. */
                    const int mode = g_child_mode;
                    const std::string ip = g_last_ip, nm = g_last_name;
                    const std::string did = g_last_dev_id;
                    const int port = g_last_port;
                    stopSender();
                    g_status_note = "控制台模式：已按新参数重启会话";
                    launchStream(ip, port, mode, nm, did);
                    return;
                }
            }
        }
        /* 拼接的拖拽发送开关只在 kvmRunController 入口确定：stitchcap 助手
         * 是否启动、KVM_FEATURE_FILE_DROP 是否协商都发生在握手时，SETP /
         * STITCH|side 热更新都不会重读 --file-drop。若保存时该值已变而会话
         * 保持不动，用户会在旧会话里反复拖拽却永远等不到生效，所以这里直接
         * 按新配置重连（对端需要重新确认拼接授权）。 */
        if (stitch_drop_changed && g_sender.active &&
            g_child_mode == SEND_STITCH) {
            const std::string ip = g_last_ip, nm = g_last_name;
            const std::string did = g_last_dev_id;
            const int port = g_last_port;
            stopSender();
            if (launchStream(ip, port, SEND_STITCH, nm, did))
                g_status_note = g_cfg.file_drop_send
                                    ? "已开启拖拽发送并重连拼接（对方需再次确认）"
                                    : "已关闭拖拽发送并重连拼接（对方需再次确认）";
            return;
        }
        if (reloadFailed) {
            g_settings_retry = true;
            g_status_tone = StatusTone::Error;
            g_screen = SCR_SETTINGS;
            break;
        }
        g_screen = resolveHomeScreen();
        if (g_screen == SCR_MANUAL_IP) SDL_StartTextInput();
        break;
    }
    case BTN_SET_CANCEL:
        requestLeaveSettings(false);
        break;
    case BTN_SET_RESET: {
        const bool previewLog = g_cfg_edit.show_log_window != 0;
        g_cfg_edit = AppConfig{};
        /* 手工配置的更新代理不属于可编辑项，恢复后不覆盖。 */
        g_cfg_edit.update_proxy = g_cfg.update_proxy;
        themeSetMode(ThemeMode::System);
        if (g_log_open && previewLog) closeLogWindow();
        g_status_note = settingsDirty() ? "默认值将在保存后生效" : "已是默认设置";
        g_status_tone = StatusTone::Info;
        break;
    }

    case BTN_FILE_BACK:
        closeFileTransfer();
        setScreen(g_files_origin);
        break;
    case BTN_FILE_DETACH:
        fileToggleDetached();
        break;
    case BTN_FILE_RECONNECT:
        reconnectFileTransfer();
        break;
    case BTN_FILE_CANCEL:
        if (g_file_task_active >= 0) {
            g_file_queue_paused = true;
            ftClientCancelOperation();
            g_file_message = "正在取消当前传输…";
        } else {
            ftClientCancel();
            g_file_message = "正在断开文件连接…";
        }
        break;
    case BTN_FILE_PAUSE:
        filePauseQueue();
        break;
    case BTN_FILE_RESUME:
        fileResumeQueue();
        break;
    case BTN_FILE_CANCEL_ALL:
        fileCancelAll();
        break;
    case BTN_FILE_CLEAR_DONE:
        fileClearFinished();
        break;
    case BTN_FILE_LOCAL_HOME:
        fileLocalHome();
        break;
    case BTN_FILE_LOCAL_BACK:
        fileLocalBack();
        break;
    case BTN_FILE_LOCAL_UP:
        fileLocalUp();
        break;
    case BTN_FILE_LOCAL_REFRESH:
        fileLoadLocal(g_file_local.path, false);
        break;
    case BTN_FILE_LOCAL_NEWDIR:
        fileNewFolder(false);
        break;
    case BTN_FILE_LOCAL_HIDDEN:
        g_file_local_show_hidden = !g_file_local_show_hidden;
        g_file_local_marks.clear();
        g_file_local_sel = -1;
        g_file_local_scroll = 0;
        break;
    case BTN_FILE_LOCAL_ROOTS:
        fileLocalRoots();
        break;
    case BTN_FILE_LOCAL_PATH:
        fileStartEdit(0);
        break;
    case BTN_FILE_REMOTE_HOME:
        fileRemoteHome();
        break;
    case BTN_FILE_REMOTE_BACK:
        fileRemoteBack();
        break;
    case BTN_FILE_REMOTE_UP:
        fileRemoteUp();
        break;
    case BTN_FILE_REMOTE_REFRESH:
        fileRemoteRefresh();
        break;
    case BTN_FILE_REMOTE_NEWDIR:
        fileNewFolder(true);
        break;
    case BTN_FILE_REMOTE_HIDDEN:
        g_file_remote_show_hidden = !g_file_remote_show_hidden;
        g_file_remote_marks.clear();
        g_file_remote_sel = -1;
        g_file_remote_scroll = 0;
        break;
    case BTN_FILE_REMOTE_ROOTS:
        fileRemoteRoots();
        break;
    case BTN_FILE_REMOTE_PATH:
        fileStartEdit(1);
        break;
    case BTN_FILE_UPLOAD:
        fileSendSelection(false);
        break;
    case BTN_FILE_DOWNLOAD:
        fileSendSelection(true);
        break;

    case BTN_HIST_CLEAR:
        if (!g_hist.empty()) {
            g_pending_remove = HistEntry{};
            g_history_confirm = true;
        }
        break;

    default:
        if (id >= BTN_FILE_LOCAL_ROW_BASE &&
            id < BTN_FILE_LOCAL_ROW_BASE + FILE_VISIBLE_MAX) {
            fileActivateRow(false, id - BTN_FILE_LOCAL_ROW_BASE);
            break;
        }
        if (id >= BTN_FILE_REMOTE_ROW_BASE &&
            id < BTN_FILE_REMOTE_ROW_BASE + FILE_VISIBLE_MAX) {
            fileActivateRow(true, id - BTN_FILE_REMOTE_ROW_BASE);
            break;
        }
        if (id >= BTN_FILE_LOCAL_CHECK_BASE &&
            id < BTN_FILE_LOCAL_CHECK_BASE + FILE_VISIBLE_MAX) {
            fileToggleMark(false, id - BTN_FILE_LOCAL_CHECK_BASE);
            break;
        }
        if (id >= BTN_FILE_REMOTE_CHECK_BASE &&
            id < BTN_FILE_REMOTE_CHECK_BASE + FILE_VISIBLE_MAX) {
            fileToggleMark(true, id - BTN_FILE_REMOTE_CHECK_BASE);
            break;
        }
        if (id == BTN_FILE_LOCAL_CHECKALL) {
            fileToggleMarkAll(false);
            break;
        }
        if (id == BTN_FILE_REMOTE_CHECKALL) {
            fileToggleMarkAll(true);
            break;
        }
        if (id >= BTN_FILE_TASK_LOCATE_BASE &&
            id < BTN_FILE_TASK_LOCATE_BASE + FILE_TASK_VISIBLE_MAX) {
            fileLocateTask(id - BTN_FILE_TASK_LOCATE_BASE);
            break;
        }
        if (id >= BTN_FILE_TASK_REMOVE_BASE &&
            id < BTN_FILE_TASK_REMOVE_BASE + FILE_TASK_VISIBLE_MAX) {
            fileRemoveTask(id - BTN_FILE_TASK_REMOVE_BASE);
            break;
        }
        if (id >= BTN_DEV_BASE && id < BTN_DEV_BASE + FOUND_VISIBLE * 10) {
            const int rel = id - BTN_DEV_BASE;
            /* 滚轮和单击可能同批到达，只能操作用户实际看到的那一行。 */
            const int idx = g_painted_found_scroll + rel / 10;
            const int kind = rel % 10;
            if (g_screen == SCR_FOUND && idx < (int)g_devices.size()) {
                const auto &device = g_devices[idx];
                if (kind == 5) openFileTransfer(device.ip_address, device.name);
                else if (kind >= 1 && kind <= 3)
                    launchStream(device.ip_address, device.tcp_port, kind - 1, device.name);
            }
            break;
        }
        /* history rows: +0(row) / +1 投屏 / +2 扩展 / +3 拼接 / +4 删除 / +5 文件 */
        if (id >= BTN_HIST_BASE && id < BTN_HIST_CLEAR) {
            int rel = id - BTN_HIST_BASE;
            int idx = rel / 10;
            int kind = rel % 10;
            if (idx >= 0 && idx < (int)g_hist.size()) {
                const HistEntry &e = g_hist[idx];
                if (kind == 4) {
                    g_pending_remove = e;
                    g_history_confirm = true;
                } else if (kind == 5) {
                    openFileTransfer(e.ip, e.name);
                } else if (kind >= 1 && kind <= 3) {
                    launchStream(e.ip, e.port, kind - 1, e.name, e.dev_id);
                } else {
                    /* row body click: reconnect with the entry's last mode */
                    launchStream(e.ip, e.port, sendModeFromKey(e.mode), e.name,
                                 e.dev_id);
                }
            }
            break;
        }
        break;
    }
}

/* ── main ────────────────────────────────────────────────────────────────── */
int main(int argc, char *argv[])
{
    (void)argc; (void)argv;
    if (SDL_Init(SDL_INIT_VIDEO) < 0) {
        std::cerr << "SDL_Init: " << SDL_GetError() << "\n";
        return 1;
    }
    /* Auxiliary windows (log, detached file page) may be the last one closed
     * while the main window is hidden to the tray; that must not quit.
     * The hint only exists since SDL 2.24 (Ubuntu 22.04 ships 2.0.20), where
     * the old behaviour already keeps the app alive. */
#ifdef SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE
    SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");
#endif
#ifndef _WIN32
    /* Linux desktop entry association: without an explicit X11 WM_CLASS the
     * window is reported under the internal binary name ("app"), so the
     * taskbar and the mivara.desktop StartupWMClass do not match. */
#  ifdef SDL_HINT_VIDEO_X11_WMCLASS
    SDL_SetHint(SDL_HINT_VIDEO_X11_WMCLASS, "Mivara");
#  endif
#  ifdef SDL_HINT_APP_NAME
    SDL_SetHint(SDL_HINT_APP_NAME, "Mivara");
#  endif
#endif
    if (TTF_Init() < 0) {
        std::cerr << "TTF_Init: " << TTF_GetError() << "\n";
        SDL_Quit();
        return 1;
    }
    /* Before the first logPush(): a multi-week run must not grow app.log
     * without bound. */
    rotateLogFileIfLarge();

    /* Resolve the display scale before anything is measured or created — see
     * the "display scale" block for why the UI is drawn through it. */
    {
        float ddpi = 0, hdpi = 0, vdpi = 0;
        if (SDL_GetDisplayDPI(0, &ddpi, &hdpi, &vdpi) == 0 && ddpi > 0)
            g_uiScale = ddpi / 96.0f;
        if (g_uiScale < 1.0f) g_uiScale = 1.0f;
        if (g_uiScale > 3.0f) g_uiScale = 3.0f;
        /* Snap to quarter steps — Windows only offers 100/125/150/175/200%, and
         * an arbitrary factor would land every rounded edge on its own
         * sub-pixel offset. */
        g_uiScale = (float)std::lround((double)g_uiScale * 4.0) / 4.0f;
        /* The layout is fixed, so scaling must never push the window past the
         * screen: at 125% on a 768-tall panel the bottom row (保存设置 / 取消)
         * would land off-screen with no way to reach it. Round DOWN to the
         * previous quarter step, and never below 1:1 — an unscaled 992x700
         * window is the most this layout can promise. */
        SDL_Rect usable{};
        if (SDL_GetDisplayUsableBounds(0, &usable) == 0 &&
            usable.w > 0 && usable.h > 0) {
            double fit = (double)usable.w / WIN_W;
            const double fitH = (double)usable.h / WIN_H;
            if (fitH < fit) fit = fitH;
            const float capped = (float)(std::floor(fit * 4.0) / 4.0);
            if (capped < 1.0f) g_uiScale = 1.0f;
            else if (g_uiScale > capped) g_uiScale = capped;
        }
    }

    g_font   = openFont(uiPx(FONT_BODY));       /* 16 — row labels, values  */
    g_fontL  = openFontBold(uiPx(FONT_DISPLAY));
    g_fontS  = openFont(uiPx(FONT_SMALL));
    g_fontB  = openFontBold(uiPx(FONT_TITLE));  /* 22 — card titles         */
    g_fontBS = openFontBold(uiPx(FONT_BODY));
    if (!g_font || !g_fontL || !g_fontS || !g_fontB || !g_fontBS) {
        std::cerr << "找不到中文字体（msyh/simhei/NotoSansCJK）\n";
        TTF_Quit(); SDL_Quit();
        return 1;
    }

    configLoad(g_cfg);
    updateSetProxy(g_cfg.update_proxy);   /* POSIX; Windows keeps WinHTTP */
    updateSetCachedResult(g_cfg.last_update_remote);
    updateSetSeenVersion(g_cfg.last_seen_update_version);
    g_hist = historyLoad();

    /* The stored appearance must be applied before the first frame. An
     * unparsable value leaves the default (follow system) in place. */
    {
        ThemeMode m = ThemeMode::System;
        themeModeFromKey(g_cfg.theme.c_str(), m);
        themeSetMode(m);
    }

    /* Second launch: wake the copy that is already running (and keep exactly
     * one receiver competing for the ports) instead of starting a second tray. */
    if (!traySingleInstance()) {
        std::cout << "Mivara 已在运行，已唤起现有窗口。\n";
        TTF_Quit();
        SDL_Quit();
        return 0;
    }

    /* Only the primary instance touches the logon task. This also heals a
     * task that an earlier failed registration or an uninstall left behind. */
    reconcileAutoStart(g_cfg);

#ifdef _WIN32
    const Uint32 win_flags = SDL_WINDOW_BORDERLESS;
#else
    const Uint32 win_flags = 0;
#endif
    g_win = SDL_CreateWindow("Mivara v" MIVARA_VERSION, SDL_WINDOWPOS_CENTERED,
                             SDL_WINDOWPOS_CENTERED, uiPx(WIN_W), uiPx(WIN_H),
                             win_flags);
    g_ren = SDL_CreateRenderer(g_win, -1,
                               SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!g_win || !g_ren) {
        std::cerr << "SDL_CreateWindow/Renderer: " << SDL_GetError() << "\n";
        /* traySingleInstance() may already own the wake thread; leaving a
         * joinable std::thread behind turns the exit into std::terminate. */
        if (g_ren) SDL_DestroyRenderer(g_ren);
        if (g_win) SDL_DestroyWindow(g_win);
        trayShutdown();
        traySingleInstanceRelease();
        TTF_Quit();
        SDL_Quit();
        return 1;
    }
    applyMivaraWindowIcon(g_win);
#ifdef _WIN32
    /* Created borderless: toggling the caption off afterwards leaves a stale
     * DWM non-client frame that can flash the old title bar on activation.
     * The header draws our own caption controls and is the drag area;
     * WS_EX_APPWINDOW keeps the taskbar entry that WS_POPUP drops, and DWM
     * rounding gives the window its corners back. */
    SDL_SetWindowHitTest(g_win, mainWindowHitTest, nullptr);
    ensureMainWindowTaskbarEntry();
    applyRoundedWindowCorners();
#endif
    /* 细线、半透明填充和投影都需要混合。 */
    SDL_SetRenderDrawBlendMode(g_ren, SDL_BLENDMODE_BLEND);
    /* Every shape primitive below is in logical units; this is what maps them
     * onto the larger back buffer. */
    SDL_RenderSetScale(g_ren, g_uiScale, g_uiScale);

    /* Windows tray: the close button hides the window instead of ending a
     * session. Unsupported platforms keep the normal close-to-exit behaviour. */
    if (trayInit(trayTooltip())) logPush("[gui] 托盘图标已创建");
    g_tray_tip_last = trayTooltip();

    if (g_cfg.show_log_window) openLogWindow();

#ifndef _WIN32
    /* Writing SETP lines to a sender that already exited must fail the write,
     * not terminate the GUI: ignore SIGPIPE (see sendToChild). */
    signal(SIGPIPE, SIG_IGN);
#endif

    initSockets();
    logPush("[gui] app start");
    {
        char sbuf[64];
        std::snprintf(sbuf, sizeof(sbuf), "[gui] 显示缩放 %.2fx（窗口 %dx%d）",
                      g_uiScale, uiPx(WIN_W), uiPx(WIN_H));
        logPush(sbuf);
    }
#ifndef _WIN32
    {
        const std::string ps_if = wifiPowerSaveOnInterface();
        if (!ps_if.empty()) {
            logPush("[gui] 检测到无线网卡 " + ps_if +
                    " 开启了 Wi-Fi 省电（Power save: on），可能导致连接超时或丢包");
            logPush("[gui] 建议执行: sudo iw dev " + ps_if +
                    " set power_save off（持久化: nmcli con modify <连接名> 802-11-wireless.powersave 2）");
        }
    }
#endif
    updateStartupSweep();       /* drop installers left by an earlier run */

    /* auto_receive is the only startup preference. A manual stop in the
     * previous run is not a reason to stay off this time. */
    if (g_cfg.auto_receive) launchReceiver();

    /* first automatic update check ~3 s in, after startup has settled; the
     * thread is only ever started from inside the loop, so an early return
     * above can never leave a joinable worker behind */
    g_upd_auto_at = SDL_GetTicks() + 3000;

    bool running = true;
    while (running) {
        SDL_Event ev;
        bool had_event = false;
        while (SDL_PollEvent(&ev)) {
            had_event = true;
            if (ev.type == SDL_QUIT) {
                if (g_exit_no_confirm) {
                    g_exit_no_confirm = false;
                    running = false;              /* installer hand-over */
                } else if (g_exit_requested) {
                    g_exit_requested = false;
                    if (confirmExit()) {
                        stopReceiver();       /* single stop path, even on quit */
                        running = false;
                    }
                } else if (trayLive()) {
                    hideToTray();                 /* window X: keep running */
                } else {
                    running = false;
                }
            }
            else if (ev.type == SDL_WINDOWEVENT &&
                     ev.window.event == SDL_WINDOWEVENT_CLOSE) {
                if (g_log_win && ev.window.windowID == SDL_GetWindowID(g_log_win))
                    closeLogWindow();
                else if (g_file_win &&
                         ev.window.windowID == SDL_GetWindowID(g_file_win)) {
                    if (g_file_drag != FILE_DRAG_NONE) fileEndDrag();
                    closeFileTransfer();
                }
                else if (trayLive())
                    hideToTray();
                else
                    running = false;
            }
            else if (ev.type == SDL_WINDOWEVENT &&
                     ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                if (g_file_win &&
                    ev.window.windowID == SDL_GetWindowID(g_file_win)) {
                    /* A path edit belongs to whichever window had focus; do
                     * not leave SDL text input enabled for a hidden field. */
                    if (g_file_edit_side >= 0) fileStopEdit(false);
                    if (g_file_drag != FILE_DRAG_NONE &&
                        g_file_drag_win == ev.window.windowID)
                        fileEndDrag();
                    g_file_press = BTN_NONE;
                } else if (ev.window.windowID == SDL_GetWindowID(g_win)) {
                    if (g_file_drag != FILE_DRAG_NONE &&
                        g_file_drag_win == ev.window.windowID)
                        fileEndDrag();
                    g_press = BTN_NONE;
                }
            }
            else if (ev.type == SDL_WINDOWEVENT &&
                     ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
                /* SDL text input is application-global; another owner may have
                 * turned it off while this window was inactive. */
                if (g_file_win &&
                    ev.window.windowID == SDL_GetWindowID(g_file_win)) {
                    if (g_file_edit_side >= 0) SDL_StartTextInput();
                } else if (ev.window.windowID == SDL_GetWindowID(g_win)) {
                    if (g_screen == SCR_MANUAL_IP || g_pw_ask.open ||
                        g_set_pw.open)
                        SDL_StartTextInput();
                }
            }
            else if (ev.type == SDL_MOUSEWHEEL) {
                if (g_log_win && ev.wheel.windowID == SDL_GetWindowID(g_log_win)) {
                    int dir = ev.wheel.y;
                    if (ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) dir = -dir;
                    g_log_scroll -= dir * 3;
                    if (g_log_scroll < 0) g_log_scroll = 0;
                } else if (g_file_win &&
                           ev.wheel.windowID == SDL_GetWindowID(g_file_win)) {
                    if (topModal() != MODAL_NONE) continue;
                    int dir = ev.wheel.y;
                    if (ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) dir = -dir;
                    /* SDL_MouseWheelEvent.mouseX/Y only exists since 2.0.18;
                     * the focused window's mouse state is portable. */
                    int fmx = 0, fmy = 0;
                    SDL_GetMouseState(&fmx, &fmy);
                    fileScrollWheel(dir, uiCoord(fmx), uiCoord(fmy), true);
                } else if (g_screen == SCR_FILES && topModal() == MODAL_NONE) {
                    int dir = ev.wheel.y;
                    if (ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) dir = -dir;
                    int mx = 0, my = 0;
                    SDL_GetMouseState(&mx, &my);
                    fileScrollWheel(dir, uiCoord(mx), uiCoord(my), false);
                } else if (topModal() == MODAL_NONE &&
                           (g_screen == SCR_HOME || g_screen == SCR_FOUND)) {
                    const int dir = ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -ev.wheel.y : ev.wheel.y;
                    scrollDeviceList(-dir);
                }
            }
            else if (ev.type == SDL_MOUSEMOTION) {
                if (g_file_drag != FILE_DRAG_NONE &&
                    ev.motion.windowID == g_file_drag_win)
                    fileUpdateDrag(uiCoord(ev.motion.x), uiCoord(ev.motion.y));
            }
            else if (ev.type == SDL_MOUSEBUTTONDOWN &&
                     ev.button.button == SDL_BUTTON_LEFT) {
                if (g_log_win && ev.button.windowID == SDL_GetWindowID(g_log_win)) {
                    handleLogClick(uiCoord(ev.button.x), uiCoord(ev.button.y));
                } else if (g_file_win &&
                           ev.button.windowID == SDL_GetWindowID(g_file_win)) {
                    if (topModal() != MODAL_NONE) {
                        /* The main window owns the modal; keep focus there. */
                        SDL_RestoreWindow(g_win);
                        SDL_RaiseWindow(g_win);
                        SDL_SetWindowInputFocus(g_win);
                        continue;
                    }
                    g_file_press = BTN_NONE;
                    SDL_Point p{uiCoord(ev.button.x), uiCoord(ev.button.y)};
                    const FileLayout L = fileLayout(fileCanvas(true));
                    if (g_file_edit_side >= 0 &&
                        !SDL_PointInRect(&p, &L.pathBox[g_file_edit_side]))
                        fileStopEdit(false);
                    if (fileBeginResize(L, true, ev.button.windowID, p.x, p.y))
                        continue;
                    for (const Button &b : g_file_buttons) {
                        if (!b.enabled) continue;
                        if (SDL_PointInRect(&p, &b.rect)) {
                            g_file_press = b.id;
                            break;
                        }
                    }
                } else if (ev.button.windowID == SDL_GetWindowID(g_win)) {
                    g_press = BTN_NONE;
                    SDL_Point p{uiCoord(ev.button.x), uiCoord(ev.button.y)};
                    if (g_screen == SCR_FILES && g_file_edit_side >= 0) {
                        const FileLayout L = fileLayout(fileCanvas(false));
                        if (!SDL_PointInRect(&p, &L.pathBox[g_file_edit_side]))
                            fileStopEdit(false);
                    }
                    if (g_screen == SCR_FILES && topModal() == MODAL_NONE) {
                        const FileLayout L = fileLayout(fileCanvas(false));
                        if (fileBeginResize(L, false, ev.button.windowID, p.x, p.y))
                            continue;
                    }
                    const bool modal = (topModal() != MODAL_NONE);
                    for (size_t i = 0; i < g_buttons.size(); i++) {
                        const Button &b = g_buttons[i];
                        if (!b.enabled || (modal && i < g_modal_button_begin)) continue;
                        if (SDL_PointInRect(&p, &b.rect)) { g_press = b.id; break; }
                    }
                }
            }
            else if (ev.type == SDL_MOUSEBUTTONUP &&
                     ev.button.button == SDL_BUTTON_LEFT) {
                if (g_file_drag != FILE_DRAG_NONE) {
                    if (ev.button.windowID == g_file_drag_win) {
                        fileEndDrag();
                        g_press = BTN_NONE;
                        g_file_press = BTN_NONE;
                    }
                    continue;
                }
                if (g_file_win &&
                    ev.button.windowID == SDL_GetWindowID(g_file_win)) {
                    if (topModal() != MODAL_NONE) {
                        g_file_press = BTN_NONE;
                        continue;
                    }
                    SDL_Point p{uiCoord(ev.button.x), uiCoord(ev.button.y)};
                    int hit = BTN_NONE;
                    for (const Button &b : g_file_buttons) {
                        if (!b.enabled) continue;
                        if (SDL_PointInRect(&p, &b.rect)) { hit = b.id; break; }
                    }
                    g_mouse_clicks = ev.button.clicks;
                    if (g_file_press != BTN_NONE && hit == g_file_press)
                        onButton(g_file_press, true);
                    g_mouse_clicks = 0;
                    g_file_press = BTN_NONE;
                } else if (ev.button.windowID == SDL_GetWindowID(g_win)) {
                    SDL_Point p{uiCoord(ev.button.x), uiCoord(ev.button.y)};
                    int hit = BTN_NONE;
                    const bool modal = (topModal() != MODAL_NONE);
                    for (size_t i = 0; i < g_buttons.size(); i++) {
                        const Button &b = g_buttons[i];
                        if (!b.enabled || (modal && i < g_modal_button_begin)) continue;
                        if (SDL_PointInRect(&p, &b.rect)) { hit = b.id; break; }
                    }
                    g_mouse_clicks = ev.button.clicks;
                    if (g_press != BTN_NONE && hit == g_press) onButton(g_press);
                    g_mouse_clicks = 0;
                    g_press = BTN_NONE;
                }
            }
            else if (ev.type == SDL_TEXTINPUT) {
                if (g_file_win &&
                    ev.text.windowID == SDL_GetWindowID(g_file_win)) {
                    if (topModal() != MODAL_NONE) {
                        SDL_RestoreWindow(g_win);
                        SDL_RaiseWindow(g_win);
                        SDL_SetWindowInputFocus(g_win);
                        continue;
                    }
                    if (g_file_edit_side >= 0) fileEditAppend(ev.text.text);
                    continue;
                }
                /* Text goes to the TOP modal only; a lower dialog keeps its
                 * contents but does not receive keystrokes. */
                if (topModal() == MODAL_SETPW) {
                    appendPasswordInput(g_set_pw.a, ev.text.text, g_set_pw.err);
                } else if (topModal() == MODAL_PW) {
                    appendPasswordInput(g_pw_ask.text, ev.text.text,
                                        g_pw_ask.error);
                } else if (topModal() == MODAL_NONE &&
                           g_screen == SCR_FILES && g_file_edit_side >= 0) {
                    fileEditAppend(ev.text.text);
                } else if (topModal() == MODAL_NONE &&
                           g_screen == SCR_MANUAL_IP) {
                    cancelManualProbeOnEdit();
                    g_manual_field_error = false;
                    g_status_note.clear();
                    for (const char *c = ev.text.text; *c; c++) {
                        if ((isdigit((unsigned char)*c) || *c == '.') &&
                            g_manual_ip.size() < 15)
                            g_manual_ip += *c;
                    }
                }
            }
            else if (ev.type == SDL_KEYDOWN) {
                const Modal modal = topModal();
                if (g_file_win &&
                    ev.key.windowID == SDL_GetWindowID(g_file_win)) {
                    if (topModal() != MODAL_NONE) {
                        SDL_RestoreWindow(g_win);
                        SDL_RaiseWindow(g_win);
                        SDL_SetWindowInputFocus(g_win);
                        continue;
                    }
                    const SDL_Keycode sym = ev.key.keysym.sym;
                    const bool ctrl = (ev.key.keysym.mod & KMOD_CTRL) != 0;
                    if (g_file_edit_side >= 0) {
                        if (sym == SDLK_ESCAPE) {
                            fileStopEdit(false);
                        } else if (sym == SDLK_RETURN ||
                                   sym == SDLK_KP_ENTER) {
                            fileStopEdit(true);
                        } else if (sym == SDLK_BACKSPACE) {
                            fileEditBackspace();
                        } else if (ctrl && sym == SDLK_a) {
                            g_file_edit_select_all = true;
                        } else if (ctrl && sym == SDLK_v) {
                            char *clip = SDL_GetClipboardText();
                            if (clip) {
                                fileEditAppend(clip);
                                SDL_free(clip);
                            }
                        }
                    } else if (sym == SDLK_ESCAPE) {
                        closeFileTransfer();
                    }
                    continue;
                }
                if (g_screen == SCR_FILES && g_file_edit_side >= 0 &&
                    modal == MODAL_NONE) {
                    const SDL_Keycode sym = ev.key.keysym.sym;
                    const bool ctrl = (ev.key.keysym.mod & KMOD_CTRL) != 0;
                    if (sym == SDLK_ESCAPE) {
                        fileStopEdit(false);
                    } else if (sym == SDLK_RETURN ||
                               sym == SDLK_KP_ENTER) {
                        fileStopEdit(true);
                    } else if (sym == SDLK_BACKSPACE) {
                        fileEditBackspace();
                    } else if (ctrl && sym == SDLK_a) {
                        g_file_edit_select_all = true;
                    } else if (ctrl && sym == SDLK_v) {
                        char *clip = SDL_GetClipboardText();
                        if (clip) {
                            fileEditAppend(clip);
                            SDL_free(clip);
                        }
                    }
                    continue;
                }
                if (modal == MODAL_SETPW) {
                    if (ev.key.keysym.sym == SDLK_ESCAPE) {
                        closeSetPwAsk();
                    } else if (ev.key.keysym.sym == SDLK_RETURN ||
                               ev.key.keysym.sym == SDLK_KP_ENTER) {
                        submitSetPassword();
                    } else if (ev.key.keysym.sym == SDLK_BACKSPACE) {
                        if (!g_set_pw.a.empty()) g_set_pw.a.pop_back();
                        g_set_pw.err.clear();
                    } else if ((ev.key.keysym.mod & KMOD_CTRL) &&
                               ev.key.keysym.sym == SDLK_v) {
                        char *clip = SDL_GetClipboardText();
                        if (clip) {
                            appendPasswordInput(g_set_pw.a, clip, g_set_pw.err);
                            SDL_free(clip);
                        }
                    }
                    continue;
                }
                if (modal == MODAL_PW) {
                    if (ev.key.keysym.sym == SDLK_ESCAPE) {
                        closePasswordAsk(true);
                    } else if (ev.key.keysym.sym == SDLK_RETURN ||
                               ev.key.keysym.sym == SDLK_KP_ENTER) {
                        submitPassword();
                    } else if (ev.key.keysym.sym == SDLK_BACKSPACE) {
                        if (!g_pw_ask.text.empty()) g_pw_ask.text.pop_back();
                        g_pw_ask.error.clear();
                    } else if ((ev.key.keysym.mod & KMOD_CTRL) &&
                               ev.key.keysym.sym == SDLK_v) {
                        /* Ctrl+V: SDL only turns a paste into SDL_TEXTINPUT on
                         * some platforms, so read the clipboard directly. */
                        char *clip = SDL_GetClipboardText();
                        if (clip) {
                            appendPasswordInput(g_pw_ask.text, clip,
                                                g_pw_ask.error);
                            SDL_free(clip);
                        }
                    }
                    continue;
                }
                if (modal == MODAL_AUTH) {
                    if (ev.key.keysym.sym == SDLK_ESCAPE)
                        answerAuthAsk(false);   /* default answer is 拒绝 */
                    continue;
                }
                if (modal == MODAL_HISTORY) {
                    if (ev.key.keysym.sym == SDLK_ESCAPE) g_history_confirm = false;
                    continue;
                }
                if (modal == MODAL_DISCARD) {
                    if (ev.key.keysym.sym == SDLK_ESCAPE)
                        g_discard_open = false;
                    continue;
                }
                if (g_screen == SCR_SETTINGS && !ev.key.repeat && ev.key.keysym.sym == SDLK_s &&
                    (ev.key.keysym.mod & (KMOD_CTRL | KMOD_GUI))) {
                    onButton(BTN_SET_OK);
                    continue;
                }
                if (ev.key.keysym.sym == SDLK_ESCAPE) {
                    if (g_screen == SCR_MANUAL_IP) {
                        onButton(BTN_MANUAL_BACK);
                    } else if (g_screen == SCR_HOME && g_recv_details_open) {
                        g_recv_details_open = false;
                    } else if (g_screen == SCR_SEARCHING || g_screen == SCR_FOUND ||
                               g_screen == SCR_NOT_FOUND) {
                        onButton(BTN_SEARCH_HOME);
                    } else if (g_screen == SCR_SETTINGS) {
                        if (!ev.key.repeat) requestLeaveSettings(false);
                    } else if (g_screen == SCR_FILES) {
                        onButton(BTN_FILE_BACK);
                    } else if (g_screen != SCR_HOME) {
                        /* Session screens return to Home without stopping the
                         * child; stopping stays an explicit button action. */
                        setScreen(SCR_HOME);
                    }
                }
                else if ((g_screen == SCR_HOME || g_screen == SCR_FOUND) &&
                         (ev.key.keysym.sym == SDLK_PAGEUP || ev.key.keysym.sym == SDLK_PAGEDOWN)) {
                    onButton(ev.key.keysym.sym == SDLK_PAGEUP ? BTN_PAGE_PREV : BTN_PAGE_NEXT);
                }
                else if (g_screen == SCR_MANUAL_IP && ev.key.keysym.sym == SDLK_v &&
                         (ev.key.keysym.mod & (KMOD_CTRL | KMOD_GUI))) {
                    pasteManualAddress();
                }
                else if (g_screen == SCR_MANUAL_IP &&
                         ev.key.keysym.sym == SDLK_BACKSPACE) {
                    cancelManualProbeOnEdit();
                    g_manual_field_error = false;
                    g_status_note.clear();
                    if (!g_manual_ip.empty()) g_manual_ip.pop_back();
                }
                else if (g_screen == SCR_MANUAL_IP &&
                         (ev.key.keysym.sym == SDLK_RETURN || ev.key.keysym.sym == SDLK_KP_ENTER)) {
                    onButton(BTN_MANUAL_CONNECT);
                }
            }
        }

        tickPendingProbe();
        processSearchUpdates();
        drainChildStats();          /* STAT lines from the reader threads */
        drainFileEvents();          /* structured file-client worker events */
        filePump();                 /* start the next queued transfer when idle */
        tickAuthDialogs();
        tickRecvState();            /* STARTING must not last forever */

        /* async update check / download completion (main thread only) */
        {
            UpdateInfo upd;
            if (updateTake(upd)) {
                g_ui_dirty = true;
                if (upd.is_download) {
                    if (upd.state == UpdateState::Downloaded) {
                        logPush("[gui] 更新包已下载：" + upd.remote_tag);
                        /* the header button asked for download→install in one
                         * go; a live session is the one thing that defers it */
                        if (g_upd_auto_install) {
                            g_upd_auto_install = false;
                            if (g_sender.active || g_receiver.active || g_file_open)
                                logPush("[gui] 会话进行中：更新已就绪，结束会话后点右上角安装");
                            else
                                startInstall();
                        }
                    }
                    else if (upd.state == UpdateState::Available && upd.detail == "cancelled") {
                        g_upd_auto_install = false;
                        logPush("[gui] 已取消下载");
                    }
                    else if (upd.state == UpdateState::Failed) {
                        g_upd_auto_install = false;
                        logPush("[gui] 更新下载失败：" + updateErrorText(upd.detail) +
                                (upd.error_log.empty() ? "" : "（" + upd.error_log + "）"));
                    }
                } else {
                    g_cfg.last_update_check = (long long)std::time(nullptr);
                    const bool aborted = (upd.state == UpdateState::Failed &&
                                          upd.detail == "aborted");
                    const bool refresh_failed = upd.stale ||
                        (upd.state == UpdateState::Failed && !aborted);
                    if (upd.stale) {
                        /* A failed refresh with a cached release: keep the
                         * last good result (and its tag downloadable) and
                         * only record the failure time. */
                        g_cfg.last_update_fail = g_cfg.last_update_check;
                    } else if (upd.state == UpdateState::Available ||
                               upd.state == UpdateState::UpToDate) {
                        g_cfg.last_update_ok = g_cfg.last_update_check;
                        g_cfg.last_update_fail = 0;
                        g_cfg.last_update_remote =
                            (upd.state == UpdateState::Available) ? upd.remote_tag
                                                                  : std::string();
                    } else if (!aborted) {
                        g_cfg.last_update_fail = g_cfg.last_update_check;
                    }
                    /* A valid manifest advances the anti-rollback high-water,
                     * even when the release is not newer than this build. */
                    if (!upd.manifest_seen.empty() &&
                        (g_cfg.last_seen_update_version.empty() ||
                         updateVersionGreater(upd.manifest_seen,
                                              g_cfg.last_seen_update_version)))
                        g_cfg.last_seen_update_version = upd.manifest_seen;
                    if (refresh_failed) {
                        /* Short in-session backoff instead of waiting for the
                         * next launch (or a whole day). */
                        g_upd_auto_checked = false;
                        g_upd_auto_at = SDL_GetTicks() + kUpdAutoRetryMs;
                    } else {
                        g_upd_auto_checked = true;   /* cancel any pending retry */
                    }
                    configSave(g_cfg);
                    if (upd.stale)
                        logPush("[gui] 更新检查失败：" + updateErrorText(upd.detail) +
                                "（沿用上次结果 " + upd.remote_tag + "）" +
                                (upd.error_log.empty() ? "" : "（" + upd.error_log + "）"));
                    else if (upd.state == UpdateState::Available)
                        logPush("[gui] 更新检查：发现新版本 " + upd.remote_tag +
                                (upd.required ? "（必须更新）" : ""));
                    else if (upd.state == UpdateState::UpToDate)
                        logPush(std::string("[gui] 更新检查：已是最新版本（v") +
                                MIVARA_VERSION + "）");
                    else if (!aborted)
                        logPush("[gui] 更新检查失败：" + updateErrorText(upd.detail) +
                                (upd.error_log.empty() ? "" : "（" + upd.error_log + "）"));
                    if ((upd.stale || upd.state == UpdateState::Available) &&
                        !upd.notes.empty())
                        logPush("[gui] 更新说明：" + upd.notes.substr(0, 500));
                }
            }
            /* Automatic check: due after 24 h since a SUCCESS, or 30 min after
             * a FAILURE (manual checks themselves are never throttled). A
             * failed check schedules an in-session retry in 30 min; if a
             * previous session failed recently, this launch waits out the
             * remainder instead of skipping the whole launch. */
            if (!g_upd_auto_checked && g_cfg.auto_check_update &&
                SDL_GetTicks() >= g_upd_auto_at) {
                const long long now = (long long)std::time(nullptr);
                const bool ok_fresh =
                    g_cfg.last_update_ok > 0 &&
                    now - g_cfg.last_update_ok < kUpdAutoOkSec;
                const bool fail_fresh =
                    !ok_fresh && g_cfg.last_update_fail > 0 &&
                    now - g_cfg.last_update_fail < kUpdAutoFailSec;
                if (ok_fresh) {
                    g_upd_auto_checked = true;
                } else if (fail_fresh) {
                    long long wait = kUpdAutoFailSec -
                                     (now - g_cfg.last_update_fail);
                    if (wait <= 0) wait = 1;
                    if (wait > kUpdAutoFailSec) wait = kUpdAutoFailSec;
                    g_upd_auto_at = SDL_GetTicks() + (Uint32)(wait * 1000);
                } else {
                    g_upd_auto_checked = true;
                    updateCheckStart();
                }
            }
        }

        /* child exit tracking */
        if (g_sender.active && childExited(g_sender, "sender")) {
            g_ui_dirty = true;
            drainChildStats();
            g_child_extend = false;
            g_stitch_reconnecting = false;
            std::string err;
            {
                std::lock_guard<std::mutex> lk(g_stats_mtx);
                if (g_stats.valid && g_stats.event == "error" &&
                    !g_stats.msg.empty())
                    err = g_stats.msg;
            }
            if (g_sender_stop_requested) err.clear();
            g_send_phase = err.empty() ? SP_IDLE : SP_FAILED;
            g_auth_wait_note.clear();
            g_pw_sender_pending = false;
            g_pw_sender_error.clear();
            if (g_pw_ask.open && !g_pw_file_transfer)
                closePasswordAsk(false);
            if (!err.empty()) {
                const std::string msg = "连接失败：" + senderErrorText(err);
                g_status_note = msg;
                g_status_tone = StatusTone::Error;
                /* The home card's title already says 连接失败, so the card's
                 * own copy of the reason stays bare; the status line keeps the
                 * prefixed version. This copy must survive the settings page
                 * clearing g_status_note. */
                g_sender_fail_reason = senderErrorText(err);
            } else {
                g_status_note = "会话已结束";
                g_status_tone = StatusTone::Info;
                g_sender_fail_reason.clear();
            }
            if (g_hidden)
                trayNotify("会话已结束", err.empty() ? "会话已结束，单击托盘图标查看"
                                                     : senderErrorText(err));
        }
        if (g_receiver.active && childExited(g_receiver, "receiver")) {
            /* Apply the final lines with the launch generation (so a bind /
             * auth_config token survives), then bump it so nothing this dead
             * process queued can ever write WAITING again. A user stop goes
             * through stopReceiver(), which already made active=false, so
             * reaching this block means an unexpected exit. */
            g_ui_dirty = true;
            drainChildStats();
            ++g_recv_epoch;
            closeAuthAsk(-1);
            std::string err;
            {
                std::lock_guard<std::mutex> lk(g_recv_mtx);
                err = g_recv_error;
                g_recv_peer.clear();
                if (err.empty()) g_recv_error = "receiver_exited";
                g_recv_services = RecvServices{};
                g_recv_state = RSV_FAILED;
                err = g_recv_error;
            }
            g_recv_started_at = 0;
            logPush("[gui] 接收服务意外退出：" + receiverErrorText(err));
        }

        /* tray requests: 显示主界面 / 退出 / a history host from the menu
         * (never touches the settings). Drain unconditionally: the
         * single-instance wake channel outlives the icon, so a shell-rejected
         * icon must not strand a second launch's show request (issue 19).
         * Only the tooltip and the menu snapshot need a live icon. */
        {
            const TrayRequests tr = trayTakeRequests();
            if (tr.show || tr.quit || tr.stop != TRAY_STOP_NONE ||
                tr.launch != TRAY_LAUNCH_NONE)
                g_ui_dirty = true;
            if (tr.show) showFromTray();
            if (tr.quit && confirmExit()) {
                stopReceiver();           /* single stop path */
                running = false;
            }
            if (tr.stop == TRAY_STOP_SENDER) {
                if (g_sender.active) {
                    const std::string label = g_child_label;
                    stopSender();
                    g_status_note = "已停止" + label;
                    g_status_tone = StatusTone::Info;
                    /* Deliberately no setScreen(): a tray stop must not throw
                     * away an open Settings page (or its unsaved edits). */
                    if (g_hidden)
                        trayNotify("已停止" + label, "可从托盘右键重新连接");
                }
            } else if (tr.stop == TRAY_STOP_RECEIVER) {
                if (g_receiver.active) {
                    stopReceiver();
                    if (g_hidden)
                        trayNotify("接收已停止", "其他设备将无法连接到此电脑");
                }
            }
            if (tr.launch != TRAY_LAUNCH_NONE) {
                const bool modal = (topModal() != MODAL_NONE);
                const bool dirty = (g_screen == SCR_SETTINGS && settingsDirty());
                if (modal || dirty) {
                    /* The menu is reachable while hidden and from any screen;
                     * changing the screen behind a waiting dialog or unsaved
                     * settings would strand/discard them. Let the user answer
                     * first instead of bypassing requestLeaveSettings(). */
                    showFromTray();
                    trayNotify("请先完成当前操作",
                               modal ? "主界面有等待确认的窗口"
                                     : "设置尚未保存，请先保存或取消");
                } else if (tr.launch == TRAY_LAUNCH_FILES) {
                    /* The file page is interactive: it must be visible even
                     * if the icon was used while the window was hidden. */
                    openFileTransfer(tr.ip, tr.name);
                    if (g_hidden) showFromTray();
                } else if (tr.launch >= TRAY_LAUNCH_MIRROR &&
                           tr.launch <= TRAY_LAUNCH_STITCH) {
                    /* launchStream switches a live session (stop + relaunch)
                     * when the target or mode differs, and is a no-op when the
                     * same endpoint/mode is already running. The tray request
                     * echoes the chosen row's device id, so a reused address
                     * with several devices resolves to the right one. */
                    const bool started =
                        launchStream(tr.ip, tr.port,
                                     tr.launch - TRAY_LAUNCH_MIRROR, tr.name,
                                     tr.dev_id);
                    if (g_hidden) {
                        if (started) {
                            trayNotify("正在连接",
                                       sendTargetName() + " · " +
                                           sendModeLabel(g_child_mode));
                        } else if (!g_sender.active) {
                            /* launchStream's failure path only writes the
                             * home card; the user is looking at the desktop,
                             * so tell them what happened. */
                            trayNotify("无法开始会话",
                                       g_sender_fail_reason.empty()
                                           ? "发送程序没有启动"
                                           : g_sender_fail_reason);
                        } else {
                            trayNotify("Mivara",
                                       g_status_note.empty()
                                           ? "当前会话已在运行"
                                           : g_status_note);
                        }
                    }
                }
            }
            if (trayLive()) {
                const std::string tip = trayTooltip();
                if (tip != g_tray_tip_last) {
                    g_tray_tip_last = tip;
                    traySetTooltip(tip);
                }
                trayMenuSync();
            }
        }

        /* Repaint gate: a frame is drawn only when input arrived, a collected
         * state change flagged g_ui_dirty, an animation is on screen, or the
         * idle safety tick (250 ms) fires. Drawing every vsync tick regardless
         * cost ~60 % of a core and ~12 % of the GPU on an idle window; a state
         * change that no helper flags is still painted within one tick. */
        const Uint32 frame_now = SDL_GetTicks();
        const bool animating = (topModal() != MODAL_NONE) ||
                               g_screen == SCR_SEARCHING ||
                               g_screen == SCR_FILES || g_file_detached ||
                               g_log_open;
        const Uint32 max_gap = animating ? 100u : 250u;
        if (!g_ui_dirty && !had_event &&
            (Uint32)(frame_now - g_last_frame_ms) < max_gap) {
            SDL_Delay(10);        /* no vsync hold while nothing is drawn */
            continue;
        }
        g_ui_dirty = false;
        g_last_frame_ms = frame_now;

        /* Rebuild BEFORE the hover test, not after: g_buttons must be the list
         * this frame is about to paint. The event loop above deliberately still
         * hit-tests the list that was on screen when the click happened (that is
         * what the user aimed at), but a hover computed from it would be a frame
         * stale whenever the screen changed inside the loop. */
        buildButtons();
        if (g_file_detached) {
            g_file_buttons.clear();
            std::vector<Button> *saved_target = g_btn_target;
            g_btn_target = &g_file_buttons;
            buildFileButtons();
            g_btn_target = saved_target;
        }
        int mx = -1, my = -1;
        if (SDL_GetMouseFocus() == g_win) {
            SDL_GetMouseState(&mx, &my);
            mx = uiCoord(mx);          /* device pixels -> logical layout */
            my = uiCoord(my);
        }
        g_hot = BTN_NONE;
        const bool modal = (topModal() != MODAL_NONE);
        for (size_t i = 0; i < g_buttons.size(); i++) {
            const Button &b = g_buttons[i];
            if (!b.enabled || (modal && i < g_modal_button_begin)) continue;
            if (mx >= b.rect.x && mx < b.rect.x + b.rect.w &&
                my >= b.rect.y && my < b.rect.y + b.rect.h) {
                g_hot = b.id;
                break;
            }
        }
        g_file_hot = BTN_NONE;
        g_file_split_hot = false;
        g_file_col_hot = -1;
        g_file_col_hot_side = -1;
        int cur_kind = FILE_CUR_DEFAULT;
        if (g_file_drag == FILE_DRAG_SPLIT) {
            g_file_split_hot = true;
            cur_kind = FILE_CUR_VERTICAL;
        } else if (g_file_drag == FILE_DRAG_COL) {
            g_file_col_hot = g_file_drag_col_boundary;
            g_file_col_hot_side = g_file_drag_col_side;
            cur_kind = FILE_CUR_HORIZONTAL;
        }
        if (g_file_detached && g_file_win &&
            SDL_GetMouseFocus() == g_file_win) {
            int fmx = 0, fmy = 0;
            SDL_GetMouseState(&fmx, &fmy);
            fmx = uiCoord(fmx);
            fmy = uiCoord(fmy);
            for (const Button &b : g_file_buttons) {
                if (!b.enabled) continue;
                if (fmx >= b.rect.x && fmx < b.rect.x + b.rect.w &&
                    fmy >= b.rect.y && fmy < b.rect.y + b.rect.h) {
                    g_file_hot = b.id;
                    break;
                }
            }
            if (g_file_drag == FILE_DRAG_NONE && !modal) {
                const FileLayout L = fileLayout(fileCanvas(true));
                if (fileSplitAt(L, fmx, fmy)) {
                    g_file_split_hot = true;
                    cur_kind = FILE_CUR_VERTICAL;
                } else {
                    int side = -1;
                    const int b = fileColumnBoundaryAt(L, fmx, fmy, side);
                    if (b >= 0) {
                        g_file_col_hot = b;
                        g_file_col_hot_side = side;
                        cur_kind = FILE_CUR_HORIZONTAL;
                    }
                }
            }
        } else if (!g_file_detached && g_screen == SCR_FILES && !modal &&
                   SDL_GetMouseFocus() == g_win && g_file_drag == FILE_DRAG_NONE) {
            const FileLayout L = fileLayout(fileCanvas(false));
            if (fileSplitAt(L, mx, my)) {
                g_file_split_hot = true;
                cur_kind = FILE_CUR_VERTICAL;
            } else {
                int side = -1;
                const int b = fileColumnBoundaryAt(L, mx, my, side);
                if (b >= 0) {
                    g_file_col_hot = b;
                    g_file_col_hot_side = side;
                    cur_kind = FILE_CUR_HORIZONTAL;
                }
            }
        }
        fileSetCursorKind(cur_kind);
        /* Re-resolve "follow system" before painting; the call rate-limits
         * itself, and it is a no-op unless the mode is System. */
        themeTick(SDL_GetTicks());
        renderScreen(mx, my);
        if (g_log_open) renderLogWindow();
        renderFileWindow();
    }

    if (g_search_thread.joinable()) {
        ++g_search_generation;
        g_search_cancel = true;
        g_search_thread.join();
    }
    updateJoin();               /* abort + join any in-flight check/download */
    cancelPendingProbe();       /* detached probe results are ignored from here */
    closeFileTransfer();        /* close 17086, release password wait, join worker */
    stopChild(g_sender, g_child_extend);
    stopChild(g_receiver);
    trayShutdown();             /* remove the icon before the window goes away */
    traySingleInstanceRelease();
    closeLogWindow();
    cleanupSockets();
    if (g_font)  TTF_CloseFont(g_font);
    if (g_fontL) TTF_CloseFont(g_fontL);
    if (g_fontS) TTF_CloseFont(g_fontS);
    if (g_fontB) TTF_CloseFont(g_fontB);
    if (g_fontBS) TTF_CloseFont(g_fontBS);
    TTF_Quit();
    SDL_SetCursor(SDL_GetDefaultCursor());
    dropMasks(g_ren);           /* a mask texture may not outlive its renderer */
    SDL_DestroyRenderer(g_ren);
    SDL_DestroyWindow(g_win);
    if (g_file_cur_v) SDL_FreeCursor(g_file_cur_v);
    if (g_file_cur_h) SDL_FreeCursor(g_file_cur_h);
    g_file_cur_v = nullptr;
    g_file_cur_h = nullptr;
    SDL_Quit();
    return 0;
}
