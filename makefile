# ============================================================================
# Mivara PROJECT MAKEFILE  –  Screen Extender / Screen Share Application
# ============================================================================
#
# Platforms  : Linux · macOS · Windows (MinGW / MSYS2)
# C++ std    : C++17
#
# Layout     : sources in src/, objects in build/, binaries + runtime
#              DLLs in bin/.  Binaries are linked per-target:
#                sender   – console, no SDL (capture + stream only)
#                receiver – SDL2 (video window)
#                app      – SDL2 + SDL2_ttf (Chinese GUI launcher)
#
# Key targets
#   make                – build all components (portable, default)
#   make NATIVE=1       – local-only host-tuned build (never package/distribute)
#   make app            – build launcher only
#   make sender         – build sender only
#   make receiver       – build receiver only
#   make debug          – build with debug symbols
#   make clean          – remove build artefacts
#   make check          – verify build environment + sources
#   make fetch-ffmpeg   – download the pinned LGPL FFmpeg shared build (tmp/ffmpeg-lgpl)
#   make install-deps   – install system dependencies (Linux / macOS / MSYS2)
#   make run            – run launcher
#   make run-sender     – run sender directly
#   make run-receiver   – run receiver directly
#   make help           – print this summary
#
# ============================================================================

# --- RUNTIME OPTIMIZATIONS ---
# The default build is PORTABLE: every binary we might redistribute must run
# on any CPU of the same architecture. On x86_64 that means the baseline ISA
# (-march=x86-64), never -march=native: a native build made on an AVX-512 host
# crashes older x86_64 CPUs with STATUS_ILLEGAL_INSTRUCTION (0xC000001D).
# On other architectures no -march override is added (-O3 -flto is portable).
# For a local-only optimized build use `make NATIVE=1` (-march=native). It
# removes bin/portable.stamp, so installer/Mivara.iss and the release scripts
# refuse to package it.
# -O3: maximum optimization; -flto: link-time optimization.
UNAME_M := $(shell uname -m 2>/dev/null || echo x86_64)
ifneq ($(filter x86_64 amd64,$(UNAME_M)),)
    PORTABLE_MARCH := -march=x86-64
    PORTABLE_FLAGS := -O3 $(PORTABLE_MARCH) -flto
else
    PORTABLE_MARCH :=
    PORTABLE_FLAGS := -O3 -flto
endif
OPT_FLAGS ?= $(PORTABLE_FLAGS)
ifeq ($(NATIVE),1)
    OPT_FLAGS := -O3 -march=native -flto
endif

CXX      = g++
CC       = gcc
CXXFLAGS = -std=c++17 -Wall -Wextra -Wno-unused-parameter $(OPT_FLAGS)
CFLAGS   = $(OPT_FLAGS) -Wall -Wextra
SRCDIR   = src
BUILDDIR = build
BINDIR   = bin
# Records the compiler flags of the current objects so changing OPT_FLAGS
# (e.g. switching between NATIVE=1 and portable) rebuilds everything instead
# of silently linking stale native objects.
FLAGS_STAMP := $(BUILDDIR)/.build-flags
# Present in bin/ only for a default portable build; installer/Mivara.iss and
# the release scripts require it (and check its contents) before packaging.
PORTABLE_STAMP := $(BINDIR)/portable.stamp

# Sources are grouped into functional modules under src/. The three executable
# entry points (app.cpp, sender.cpp, receiver.cpp) and version.h stay at the
# root. Objects stay flat in build/ (every source basename is unique) and make
# finds the sources through VPATH; every module directory is on the include
# path so the bare `#include "auth.h"` style keeps working across modules.
SRC_SUBDIRS  := core net capture codec kvm transfer update ui
SRC_INCLUDES := -I$(SRCDIR) $(addprefix -I$(SRCDIR)/,$(SRC_SUBDIRS))
vpath %.cpp $(SRCDIR) $(addprefix $(SRCDIR)/,$(SRC_SUBDIRS))
vpath %.c   $(SRCDIR) $(addprefix $(SRCDIR)/,$(SRC_SUBDIRS))

CXXFLAGS += $(SRC_INCLUDES)
CFLAGS   += $(SRC_INCLUDES)

# ============================================================================
# PLATFORM DETECTION
# ============================================================================

UNAME_S := $(shell uname -s 2>/dev/null || echo Windows)

# --------------------------------------------------------------------------
# Linux
# --------------------------------------------------------------------------
ifeq ($(UNAME_S),Linux)
    PLATFORM := linux
    EXE      :=

    # SDL2 – prefer pkg-config, then sdl2-config, then plain -l flags.
    ifneq ($(shell pkg-config --exists sdl2 SDL2_ttf 2>/dev/null && echo 1),)
        SDL_CFLAGS := $(shell pkg-config --cflags sdl2 SDL2_ttf)
        SDL_LIBS   := $(shell pkg-config --libs   sdl2 SDL2_ttf)
    else ifneq ($(shell pkg-config --exists sdl2 2>/dev/null && echo 1),)
        SDL_CFLAGS := $(shell pkg-config --cflags sdl2)
        SDL_LIBS   := $(shell pkg-config --libs sdl2) -lSDL2_ttf
    else ifneq ($(shell which sdl2-config 2>/dev/null),)
        SDL_CFLAGS := $(shell sdl2-config --cflags)
        SDL_LIBS   := $(shell sdl2-config --libs) -lSDL2_ttf
    else
        SDL_CFLAGS := -I/usr/include/SDL2 -D_REENTRANT
        SDL_LIBS   := -lSDL2 -lSDL2_ttf
    endif

    CXXFLAGS += -D_REENTRANT -D_FILE_OFFSET_BITS=64
    NET_LIBS := -lpthread
    # libcurl: in-process HTTPS for the POSIX updater (update.cpp). Windows
    # keeps WinHTTP, so these stay empty there.
    ifneq ($(shell pkg-config --exists libcurl 2>/dev/null && echo 1),)
        CURL_CFLAGS := $(shell pkg-config --cflags libcurl)
        CURL_LIBS   := $(shell pkg-config --libs   libcurl)
    else
        CURL_CFLAGS :=
        CURL_LIBS   := -lcurl
    endif
    # GCC 6/7/8 keep std::filesystem in a separate library.
    GCC_MAJOR := $(shell $(CXX) -dumpversion | cut -d. -f1)
    ifneq ($(filter 6 7 8,$(GCC_MAJOR)),)
        NET_LIBS += -lstdc++fs
    endif
    SENDER_LIBS   := $(NET_LIBS) $(OPT_FLAGS) -lX11 -lXi -lXfixes -ldl
    # -lXrandr: receiver's live display-size probe (src/receiver.cpp)
    RECEIVER_LIBS := $(SDL_LIBS) $(NET_LIBS) $(OPT_FLAGS) -lX11 -lXrandr -ldl
    APP_LIBS      := $(SDL_LIBS) $(NET_LIBS) $(OPT_FLAGS)
    UPD_SIGN_LIBS := -lpthread   # auth.cpp uses std::mutex / std::call_once
    RES_ADMIN     :=
endif

# --------------------------------------------------------------------------
# macOS
# --------------------------------------------------------------------------
ifeq ($(UNAME_S),Darwin)
    PLATFORM := macos
    EXE      :=

    BREW_PREFIX := $(shell brew --prefix 2>/dev/null || echo /usr/local)

    SDL_CFLAGS := -I$(BREW_PREFIX)/include/SDL2
    SDL_LIBS   := -L$(BREW_PREFIX)/lib -lSDL2 -lSDL2_ttf

    CXXFLAGS += -D_FILE_OFFSET_BITS=64
    NET_LIBS := -lpthread
    # System libcurl from the SDK (Homebrew's curl is keg-only, so it is not
    # found through -L$(BREW_PREFIX)/lib and needs no package).
    CURL_CFLAGS :=
    CURL_LIBS   := -lcurl
    SENDER_LIBS   := $(NET_LIBS) $(OPT_FLAGS) -framework CoreGraphics -framework CoreFoundation
    RECEIVER_LIBS := $(SDL_LIBS) $(NET_LIBS) $(OPT_FLAGS)
    APP_LIBS      := $(SDL_LIBS) $(NET_LIBS) $(OPT_FLAGS)
    UPD_SIGN_LIBS :=
    RES_ADMIN     :=
endif

# --------------------------------------------------------------------------
# Windows (MinGW / MSYS2)
# --------------------------------------------------------------------------
ifeq ($(OS),Windows_NT)
    PLATFORM := windows
    EXE      := .exe

    SDL2_PREFIX ?= C:/msys64/mingw64

    # Prefer MSYS2 pkg-config: it supplies SDL2main and the correct library order.
    ifneq ($(shell pkg-config --exists sdl2 SDL2_ttf 2>/dev/null && echo 1),)
        SDL_CFLAGS := $(shell pkg-config --cflags sdl2 SDL2_ttf)
        SDL_LIBS   := $(shell pkg-config --libs sdl2 SDL2_ttf)
    else
        SDL_CFLAGS := -I$(SDL2_PREFIX)/include/SDL2
        SDL_LIBS   := -L$(SDL2_PREFIX)/lib -lmingw32 -mwindows -lSDL2main -lSDL2 -lSDL2_ttf
    endif

    CXXFLAGS += -DWIN32_LEAN_AND_MEAN
    CFLAGS   += -DWIN32_LEAN_AND_MEAN

    NET_LIBS := -lws2_32 -liphlpapi -lpthread
    # sender: console subsystem (logs + Ctrl+C graceful stop), no SDL
    # -lsetupapi: enable/disable the Root\MttVDD device (vdd.cpp)
    # -ladvapi32: registry override lookup for vdd_settings.xml (vdd.cpp)
    # -luser32: stitch KVM (hooks, Raw Input, SendInput, MessageBox) in kvm.cpp
    # -lole32/-luuid/-lshell32/-lshlwapi: 17085 file-drop channel (drop.cpp,
    # dropshell.cpp); -ladvapi32 also covers CreateProcessWithTokenW for the
    # Medium-integrity stitchcap helper.
    # -ld3d11/-ldxgi: DXGI Desktop Duplication capture (capture_dda.cpp).
    SENDER_LIBS   := $(NET_LIBS) $(OPT_FLAGS) -lgdi32 -lsetupapi -ladvapi32 \
                     -luser32 -lole32 -loleaut32 -luuid -lshell32 -lshlwapi \
                     -ld3d11 -ldxgi
    # -lgdi32: the stitch drag ghost overlay (kvm.cpp, target side) draws into
    # a 32-bit DIB and pushes it with UpdateLayeredWindow.
    RECEIVER_LIBS := $(SDL_LIBS) $(NET_LIBS) $(OPT_FLAGS) -luser32 -lgdi32 \
                     -ladvapi32 -lole32 -loleaut32 -luuid -lshell32 -lshlwapi
    # app: -lwinhttp (update check/download), -lbcrypt (SHA-256 via CNG),
    #      -ladvapi32 (SetNamedSecurityInfo + SDDL on the update directory),
    #      -lshell32 + -luser32 (tray icon, balloons, exit confirmation)
    APP_LIBS      := $(SDL_LIBS) $(NET_LIBS) $(OPT_FLAGS) -lsetupapi \
                     -lwinhttp -lbcrypt -ladvapi32 -lshell32 -luser32
    # -lpthread: auth.cpp's std::mutex; -lbcrypt: RtlGenRandom
    UPD_SIGN_LIBS := -lpthread -lbcrypt
    # requireAdministrator manifest resource for sender + app
    RES_ADMIN := $(BUILDDIR)/admin_rc.o
endif

# ============================================================================
# FFMPEG (libavcodec / libavutil / libswscale) – codec.cpp, sender, receiver
# ============================================================================
# Pinned LGPL-3.0-or-later shared build from FFmpeg-Builds (no x264/x265).
# Never link the MSYS2/distro FFmpeg packages here: those are GPL builds and
# would force the released sender/receiver binaries under GPL.
FFMPEG_LGPL_DIR ?= $(CURDIR)/tmp/ffmpeg-lgpl
FFMPEG_ABS      := $(abspath $(FFMPEG_LGPL_DIR))
FFMPEG_HEADER   := $(FFMPEG_ABS)/include/libavcodec/avcodec.h
FFMPEG_CFLAGS   := -I$(FFMPEG_ABS)/include
ifeq ($(PLATFORM),linux)
    FFMPEG_LIBS := -L$(FFMPEG_ABS)/lib -Wl,-rpath,$(FFMPEG_ABS)/lib -lavcodec -lswscale -lavutil
else
    FFMPEG_LIBS := -L$(FFMPEG_ABS)/lib -lavcodec -lswscale -lavutil
endif

# sender + receiver link the codec stack (app stays FFmpeg-free)
SENDER_LIBS   += $(FFMPEG_LIBS)
RECEIVER_LIBS += $(FFMPEG_LIBS)

# app links libcurl on POSIX (empty on Windows: WinHTTP is in APP_LIBS above)
APP_LIBS += $(CURL_LIBS)

# Windows: copy the mingw64 runtime DLL closure into bin/ (wired into 'all')
ifeq ($(OS),Windows_NT)
    DLL_TARGET := copy-dlls
    STITCHCAP_BIN := $(BINDIR)/stitchcap.exe
else
    DLL_TARGET :=
    STITCHCAP_BIN :=
endif

# ============================================================================
# BINARY NAMES & OBJECTS
# ============================================================================

SENDER_BIN   := $(BINDIR)/sender$(EXE)
RECEIVER_BIN := $(BINDIR)/receiver$(EXE)
APP_BIN      := $(BINDIR)/app$(EXE)
UPD_SIGN_BIN := $(BINDIR)/upd_sign$(EXE)

OBJ_DISCOVER := $(BUILDDIR)/discover.o
OBJ_PORTS    := $(BUILDDIR)/ports.o
OBJ_VDD      := $(BUILDDIR)/vdd.o
OBJ_CODEC    := $(BUILDDIR)/codec.o
OBJ_CONFIG   := $(BUILDDIR)/config.o
OBJ_HISTORY  := $(BUILDDIR)/history.o
OBJ_APP      := $(BUILDDIR)/app.o
OBJ_SENDER   := $(BUILDDIR)/sender.o
OBJ_RECEIVER := $(BUILDDIR)/receiver.o
OBJ_UPDATE   := $(BUILDDIR)/update.o
OBJ_UPDATE_MANIFEST := $(BUILDDIR)/update_manifest.o
OBJ_UPDATE_SIGNATURE := $(BUILDDIR)/update_signature.o
OBJ_TWEETNACL := $(BUILDDIR)/tweetnacl.o
OBJ_TWEETNACL_RANDOM := $(BUILDDIR)/tweetnacl_random.o
OBJ_UPD_SIGN := $(BUILDDIR)/upd_sign.o
OBJ_THEME    := $(BUILDDIR)/theme.o
OBJ_KVM_CORE := $(BUILDDIR)/kvm_core.o
OBJ_KVM_TARGET := $(BUILDDIR)/kvm_target.o
OBJ_KVM_X11  := $(BUILDDIR)/kvm_x11.o
OBJ_KVM_X11_CTL := $(BUILDDIR)/kvm_x11_ctl.o
OBJ_KVM_GHOST := $(BUILDDIR)/kvm_ghost_x11.o
OBJ_KVM_STUB := $(BUILDDIR)/kvm_stub.o
# Platform backend: Windows hooks/SendInput, Linux/X11 XTest, stubs elsewhere.
ifeq ($(PLATFORM),windows)
OBJ_KVM      := $(BUILDDIR)/kvm.o
OBJ_KVM_CTL  :=
OBJ_KVM_GHOST_VIS :=
else ifeq ($(PLATFORM),linux)
OBJ_KVM      := $(OBJ_KVM_X11)
OBJ_KVM_CTL  := $(OBJ_KVM_X11_CTL)
OBJ_KVM_GHOST_VIS := $(OBJ_KVM_GHOST)
else
OBJ_KVM      := $(OBJ_KVM_STUB)
OBJ_KVM_CTL  :=
OBJ_KVM_GHOST_VIS :=
endif
OBJ_AUTH     := $(BUILDDIR)/auth.o
OBJ_TRAY     := $(BUILDDIR)/tray.o
OBJ_DROP     := $(BUILDDIR)/drop.o
OBJ_DROPSHELL := $(BUILDDIR)/dropshell.o
OBJ_FILEXFER := $(BUILDDIR)/filexfer.o
OBJ_CLIPBOARD := $(BUILDDIR)/clipboard.o
OBJ_STITCHCAP := $(BUILDDIR)/stitchcap.o
OBJ_CAPTURE_DDA := $(BUILDDIR)/capture_dda.o

# ============================================================================
# PHONY TARGET DECLARATIONS
# ============================================================================

.PHONY: all clean debug sender receiver app run run-sender run-receiver check install-deps help copy-dlls package-linux sign-tool fetch-ffmpeg ffmpeg-check

# Default Target
all: $(SENDER_BIN) $(RECEIVER_BIN) $(APP_BIN) $(STITCHCAP_BIN) $(DLL_TARGET) $(PORTABLE_STAMP)
	@echo "========================================="
	@echo "Build complete!  → $(BINDIR)/"
	@echo "  sender$(EXE)   receiver$(EXE)   app$(EXE)   stitchcap$(EXE)"
	@echo "========================================="

.PHONY: FORCE
FORCE:

# Rebuild all objects when the compiler flags change. The recipe only updates
# the stamp's mtime when the recorded flags actually differ, so an unchanged
# build stays incremental.
$(FLAGS_STAMP): FORCE | $(BUILDDIR)
	@printf '%s\n' '$(OPT_FLAGS)' '$(CXXFLAGS)' '$(CFLAGS)' > $@.tmp
	@if [ -f $@ ] && [ "$$(cat $@.tmp)" = "$$(cat $@)" ]; then rm -f $@.tmp; else mv -f $@.tmp $@; fi

# bin/portable.stamp exists only when OPT_FLAGS is exactly the default
# portable set. NATIVE=1 or any custom OPT_FLAGS removes it, so a package
# cannot be built from host-specific binaries.
$(PORTABLE_STAMP): $(SENDER_BIN) $(RECEIVER_BIN) $(APP_BIN) $(STITCHCAP_BIN) | $(BINDIR)
	@if [ "$(strip $(OPT_FLAGS))" = "$(strip $(PORTABLE_FLAGS))" ]; then \
	    printf '%s\n' '$(OPT_FLAGS)' > $@.tmp && mv -f $@.tmp $@; \
	 else \
	    rm -f $@; \
	 fi

# Directory Generation Rule (Safe for concurrent parallel -j compilation)
$(BUILDDIR) $(BINDIR):
	mkdir -p $@

# ============================================================================
# COMPILATION RULES (Using High-Performance Pattern Matching)
# ============================================================================

# Prerequisites resolve through VPATH, so this covers both src/*.cpp and the
# module subdirectories while keeping objects flat in build/.
$(BUILDDIR)/%.o: %.cpp $(FLAGS_STAMP) | $(BUILDDIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILDDIR)/%.o: %.c $(FLAGS_STAMP) | $(BUILDDIR)
	$(CC) $(CFLAGS) -c $< -o $@

# requireAdministrator manifest + application icon (Windows only; empty elsewhere)
ifneq ($(RES_ADMIN),)
$(RES_ADMIN): res/admin.rc res/admin.manifest res/mivara.ico | $(BUILDDIR)
	windres res/admin.rc -O coff -o $@
endif

# SDL headers/flags only for the two SDL binaries – sender must NOT get
# -Dmain=SDL_main (pkg-config sdl2 cflags) since it links without SDL2main.
# theme.o carries SDL_Color, so it needs the SDL headers too (it has no main,
# so the -Dmain=SDL_main that comes with the cflags is harmless there).
$(OBJ_APP) $(OBJ_RECEIVER) $(OBJ_THEME): CXXFLAGS += $(SDL_CFLAGS)

# codec.o needs FFmpeg headers
$(OBJ_CODEC): CXXFLAGS += $(FFMPEG_CFLAGS)

# LGPL FFmpeg shared build must be fetched before compiling/linking the codec.
ffmpeg-check:
	@test -f "$(FFMPEG_HEADER)" || { \
	    echo "ERROR: 找不到 LGPL FFmpeg 共享构建: $(FFMPEG_HEADER)" >&2; \
	    echo "       先运行: bash scripts/release/fetch-ffmpeg.sh（或 make fetch-ffmpeg）" >&2; \
	    echo "       不要使用 MSYS2/发行版自带的 GPL 版 FFmpeg 包。" >&2; \
	    exit 1; \
	}

$(OBJ_CODEC): | ffmpeg-check

fetch-ffmpeg:
	FFMPEG_LGPL_DIR="$(FFMPEG_ABS)" bash scripts/release/fetch-ffmpeg.sh

# update.o needs libcurl headers on POSIX (empty on Windows)
$(OBJ_UPDATE): CXXFLAGS += $(CURL_CFLAGS)

# Vendored TweetNaCl (public domain): its macro-heavy C trips -Wsign-compare,
# but it is otherwise warning-clean. Do not edit the vendored source.
$(OBJ_TWEETNACL): CFLAGS += -Wno-sign-compare

# Header Change Tracking Maps
$(OBJ_DISCOVER): $(SRCDIR)/net/discover.h
$(OBJ_PORTS): $(SRCDIR)/net/ports.h
$(OBJ_VDD): $(SRCDIR)/capture/vdd.h
$(OBJ_CODEC): $(SRCDIR)/codec/codec.h $(SRCDIR)/core/proto.h
$(OBJ_CONFIG): $(SRCDIR)/core/config.h $(SRCDIR)/core/auth.h
$(OBJ_HISTORY): $(SRCDIR)/core/history.h $(SRCDIR)/core/config.h
$(OBJ_UPDATE): $(SRCDIR)/update/update.h $(SRCDIR)/update/update_manifest.h $(SRCDIR)/update/update_signature.h $(SRCDIR)/update/update_pubkey.h $(SRCDIR)/core/auth.h $(SRCDIR)/version.h
$(OBJ_UPDATE_MANIFEST): $(SRCDIR)/update/update_manifest.h $(SRCDIR)/update/update.h
$(OBJ_UPDATE_SIGNATURE): $(SRCDIR)/update/update_signature.h $(SRCDIR)/update/update_pubkey.h $(SRCDIR)/update/tweetnacl.h
$(OBJ_TWEETNACL): $(SRCDIR)/update/tweetnacl.h
$(OBJ_TWEETNACL_RANDOM): $(SRCDIR)/core/auth.h
$(OBJ_UPD_SIGN): $(SRCDIR)/update/tweetnacl.h $(SRCDIR)/core/auth.h $(SRCDIR)/update/update_signature.h $(SRCDIR)/update/update_pubkey.h
$(OBJ_THEME): $(SRCDIR)/ui/theme.h
$(OBJ_KVM): $(SRCDIR)/kvm/kvm.h $(SRCDIR)/kvm/kvm_core.h $(SRCDIR)/kvm/kvm_event_queue.h $(SRCDIR)/kvm/kvm_target.h $(SRCDIR)/core/proto.h $(SRCDIR)/core/auth.h $(SRCDIR)/core/statout.h $(SRCDIR)/transfer/drop.h $(SRCDIR)/kvm/kvm_ghost_x11.h
$(OBJ_KVM_CORE): $(SRCDIR)/kvm/kvm_core.h $(SRCDIR)/kvm/kvm.h $(SRCDIR)/core/proto.h $(SRCDIR)/core/auth.h
$(OBJ_KVM_TARGET): $(SRCDIR)/kvm/kvm_target.h $(SRCDIR)/kvm/kvm_core.h $(SRCDIR)/kvm/kvm.h $(SRCDIR)/core/auth.h $(SRCDIR)/transfer/drop.h $(SRCDIR)/core/proto.h
$(OBJ_KVM_X11_CTL): $(SRCDIR)/kvm/kvm.h $(SRCDIR)/kvm/kvm_core.h $(SRCDIR)/kvm/kvm_event_queue.h $(SRCDIR)/core/proto.h $(SRCDIR)/core/auth.h $(SRCDIR)/core/statout.h $(SRCDIR)/transfer/drop.h $(SRCDIR)/kvm/kvm_ghost_x11.h
$(OBJ_KVM_GHOST): $(SRCDIR)/kvm/kvm_ghost_x11.h
$(OBJ_AUTH): $(SRCDIR)/core/auth.h
$(OBJ_TRAY): $(SRCDIR)/ui/tray.h
$(OBJ_DROP): $(SRCDIR)/transfer/drop.h $(SRCDIR)/core/auth.h $(SRCDIR)/transfer/dropshell.h $(SRCDIR)/core/statout.h
$(OBJ_DROPSHELL): $(SRCDIR)/transfer/drop.h $(SRCDIR)/transfer/dropshell.h
$(OBJ_STITCHCAP): $(SRCDIR)/transfer/drop.h
$(OBJ_FILEXFER): $(SRCDIR)/transfer/filexfer.h $(SRCDIR)/core/auth.h $(SRCDIR)/core/proto.h
$(OBJ_CLIPBOARD): $(SRCDIR)/transfer/clipboard.h $(SRCDIR)/core/auth.h $(SRCDIR)/core/statout.h
$(OBJ_CAPTURE_DDA): $(SRCDIR)/capture/capture_dda.h
$(OBJ_SENDER): $(SRCDIR)/net/discover.h $(SRCDIR)/kvm/kvm.h $(SRCDIR)/transfer/drop.h $(SRCDIR)/transfer/clipboard.h $(SRCDIR)/net/ports.h $(SRCDIR)/capture/vdd.h $(SRCDIR)/codec/codec.h $(SRCDIR)/core/proto.h $(SRCDIR)/core/auth.h $(SRCDIR)/core/statout.h $(SRCDIR)/version.h $(SRCDIR)/capture/capture_dda.h
$(OBJ_RECEIVER): $(SRCDIR)/net/discover.h $(SRCDIR)/kvm/kvm.h $(SRCDIR)/transfer/drop.h $(SRCDIR)/transfer/filexfer.h $(SRCDIR)/transfer/clipboard.h $(SRCDIR)/net/ports.h $(SRCDIR)/codec/codec.h $(SRCDIR)/core/proto.h $(SRCDIR)/core/auth.h $(SRCDIR)/core/config.h $(SRCDIR)/core/statout.h $(SRCDIR)/version.h
$(OBJ_APP): $(SRCDIR)/net/discover.h $(SRCDIR)/capture/vdd.h $(SRCDIR)/kvm/kvm.h $(SRCDIR)/core/config.h $(SRCDIR)/core/history.h $(SRCDIR)/transfer/filexfer.h $(SRCDIR)/update/update.h $(SRCDIR)/version.h $(SRCDIR)/ui/theme.h $(SRCDIR)/core/auth.h $(SRCDIR)/ui/tray.h $(SRCDIR)/ui/logo_icon.h

# ============================================================================
# TARGET LINKING
# ============================================================================

$(SENDER_BIN): $(OBJ_SENDER) $(OBJ_DISCOVER) $(OBJ_PORTS) $(OBJ_VDD) $(OBJ_CODEC) $(OBJ_KVM_CORE) $(OBJ_KVM) $(OBJ_KVM_CTL) $(OBJ_KVM_GHOST_VIS) $(OBJ_AUTH) $(OBJ_DROP) $(OBJ_DROPSHELL) $(OBJ_CLIPBOARD) $(OBJ_CAPTURE_DDA) $(RES_ADMIN) | $(BINDIR) ffmpeg-check
	$(CXX) $^ -o $@ $(SENDER_LIBS)
	@echo "Built $(SENDER_BIN)"

$(RECEIVER_BIN): $(OBJ_RECEIVER) $(OBJ_DISCOVER) $(OBJ_PORTS) $(OBJ_CODEC) $(OBJ_KVM_CORE) $(OBJ_KVM_TARGET) $(OBJ_KVM) $(OBJ_KVM_GHOST_VIS) $(OBJ_AUTH) $(OBJ_DROP) $(OBJ_DROPSHELL) $(OBJ_FILEXFER) $(OBJ_CLIPBOARD) $(OBJ_CONFIG) | $(BINDIR) ffmpeg-check
	$(CXX) $^ -o $@ $(RECEIVER_LIBS)
	@echo "Built $(RECEIVER_BIN)"

# Medium-integrity edge drop target (asInvoker; no RES_ADMIN). It is launched
# by sender.exe with the shell token, so it must NOT carry requireAdministrator.
ifneq ($(STITCHCAP_BIN),)
$(STITCHCAP_BIN): $(OBJ_STITCHCAP) | $(BINDIR)
	$(CXX) $^ -o $@ -mwindows -lole32 -luuid -lshell32 -luser32
	@echo "Built $(STITCHCAP_BIN)"
endif

$(APP_BIN): $(OBJ_APP) $(OBJ_DISCOVER) $(OBJ_VDD) $(OBJ_CONFIG) $(OBJ_HISTORY) $(OBJ_UPDATE) $(OBJ_UPDATE_MANIFEST) $(OBJ_UPDATE_SIGNATURE) $(OBJ_TWEETNACL) $(OBJ_TWEETNACL_RANDOM) $(OBJ_THEME) $(OBJ_AUTH) $(OBJ_TRAY) $(OBJ_FILEXFER) $(RES_ADMIN) | $(BINDIR)
	$(CXX) $^ -o $@ $(APP_LIBS)
	@echo "Built $(APP_BIN)"

# Maintainer-only Ed25519 signing tool for the update manifest. Never built
# by 'all' and never shipped; see scripts/release/manifest.sh.
sign-tool: $(UPD_SIGN_BIN)
$(UPD_SIGN_BIN): $(OBJ_UPD_SIGN) $(OBJ_UPDATE_SIGNATURE) $(OBJ_TWEETNACL) $(OBJ_TWEETNACL_RANDOM) $(OBJ_AUTH) | $(BINDIR)
	$(CXX) $^ -o $@ $(UPD_SIGN_LIBS)
	@echo "Built $(UPD_SIGN_BIN)"

# Windows: copy the LGPL FFmpeg + mingw64 runtime DLL closure into bin/
# Resolve the closure with objdump, not ldd: MSYS2's ldd debug-loads each target,
# and CreateProcess on the requireAdministrator sender/app fails with
# ERROR_ELEVATION_REQUIRED ("Permission denied"), so ldd silently reported
# nothing for exactly the two binaries that need SDL2_ttf / the FFmpeg DLLs.
# objdump reads the import tables recursively without executing anything.
copy-dlls: $(SENDER_BIN) $(RECEIVER_BIN) $(APP_BIN) $(STITCHCAP_BIN)
	@echo "Copying runtime DLLs into $(BINDIR)/ ..."
	@queue="$(SENDER_BIN) $(RECEIVER_BIN) $(APP_BIN) $(STITCHCAP_BIN)"; seen=""; \
	while [ -n "$$queue" ]; do \
	    set -- $$queue; f=$$1; shift; queue="$$*"; \
	    for d in $$(objdump -p "$$f" 2>/dev/null | awk '/DLL Name/{print $$3}'); do \
	        case " $$seen " in *" $$d "*) continue;; esac; \
	        seen="$$seen $$d"; \
	        for base in "$(FFMPEG_ABS)/bin" "/mingw64/bin"; do \
	            if [ -f "$$base/$$d" ]; then \
	                cp -f "$$base/$$d" "$(BINDIR)/" 2>/dev/null || true; \
	                break; \
	            fi; \
	        done; \
	        if [ -f "$(BINDIR)/$$d" ]; then queue="$$queue $(BINDIR)/$$d"; fi; \
	    done; \
	done
	@# MSYS2 ships SDL2 as sdl2-compat: SDL2.dll LoadLibrary()s SDL3.dll at
	@# runtime, so that dependency never appears in the objdump import walk.
	@# Ship it explicitly; fail closed rather than package a GUI that shows
	@# "Failed loading SDL3 library." on every start.
	@if [ -f "$(BINDIR)/SDL2.dll" ] && grep -aq "sdl2-compat" "$(BINDIR)/SDL2.dll"; then \
	    if [ -f /mingw64/bin/SDL3.dll ]; then \
	        cp -f /mingw64/bin/SDL3.dll "$(BINDIR)/"; \
	        echo "  + SDL3.dll (sdl2-compat runtime)"; \
	    else \
	        echo "ERROR: SDL2.dll is sdl2-compat but /mingw64/bin/SDL3.dll is missing" >&2; \
	        exit 1; \
	    fi; \
	fi
	@echo "DLL closure updated"

# Aliases
sender:   $(SENDER_BIN)
receiver: $(RECEIVER_BIN)
app:      $(APP_BIN)

# ============================================================================
# DEBUG TARGET (Disables heavy optimization flags, injects debug items)
# ============================================================================

debug: OPT_FLAGS := -g -O0 -DDEBUG
debug: clean all
	@echo "Debug build complete"

# ============================================================================
# CLEANING
# ============================================================================

clean:
	rm -rf $(BUILDDIR) $(BINDIR)
	@echo "Cleaned"

# ============================================================================
# RUN HOOKS
# ============================================================================

run: $(APP_BIN)
	./$(APP_BIN)

run-sender: $(SENDER_BIN)
	./$(SENDER_BIN)

run-receiver: $(RECEIVER_BIN)
	./$(RECEIVER_BIN)

# ============================================================================
# DIAGNOSTICS & SYSTEM ENVIRONMENT TARGETS
# ============================================================================

check:
	@echo "========================================="
	@echo "  BUILD ENVIRONMENT CHECK"
	@echo "========================================="
	@echo "  Platform : $(UNAME_S)"
	@echo "  Compiler : $(CXX)"
	@echo "  CXXFLAGS : $(CXXFLAGS)"
	@echo "========================================="
	@echo "  Source files:"
	@for f in app.cpp sender.cpp receiver.cpp \
               core/auth.cpp core/auth.h core/proto.h core/config.cpp core/config.h \
               core/history.cpp core/history.h core/statout.h \
               net/discover.cpp net/discover.h \
               net/ports.cpp net/ports.h \
               capture/vdd.cpp capture/vdd.h capture/capture_dda.cpp capture/capture_dda.h \
               codec/codec.cpp codec/codec.h \
               kvm/kvm.cpp kvm/kvm.h kvm/kvm_core.cpp kvm/kvm_core.h \
               kvm/kvm_target.cpp kvm/kvm_target.h kvm/kvm_event_queue.h \
               kvm/kvm_x11.cpp kvm/kvm_x11_ctl.cpp kvm/kvm_ghost_x11.cpp kvm/kvm_ghost_x11.h kvm/kvm_stub.cpp \
               transfer/drop.cpp transfer/drop.h transfer/dropshell.cpp transfer/dropshell.h \
               transfer/stitchcap.cpp transfer/filexfer.cpp transfer/filexfer.h \
               transfer/clipboard.cpp transfer/clipboard.h \
               update/update.cpp update/update.h update/update_manifest.cpp update/update_manifest.h \
               update/update_signature.cpp update/update_signature.h update/update_pubkey.h \
               update/tweetnacl.c update/tweetnacl.h update/tweetnacl_random.cpp update/upd_sign.cpp \
               version.h ui/theme.cpp ui/theme.h ui/tray.cpp ui/tray.h ui/logo_icon.h; do \
        if [ -f $(SRCDIR)/$$f ]; then \
            echo "    OK  $$f"; \
        else \
            echo "    MISSING  $$f"; \
        fi; \
    done
	@for f in res/admin.rc res/admin.manifest \
	           res/mivara-mark.svg res/mivara-app.svg \
	           res/mivara-16.png res/mivara-32.png \
	           res/mivara-48.png res/mivara-256.png res/mivara.ico \
	           res/mivara.desktop; do \
        if [ -f $$f ]; then \
            echo "    OK  $$f"; \
        else \
            echo "    MISSING  $$f"; \
        fi; \
    done
	@echo "========================================="
	@echo "  FFmpeg (LGPL shared, no x264/x265):"
	@if [ -f "$(FFMPEG_HEADER)" ]; then \
        echo "    OK  $(FFMPEG_LGPL_DIR)"; \
    else \
        echo "    MISSING  $(FFMPEG_HEADER)  <-- run: bash scripts/release/fetch-ffmpeg.sh"; \
    fi
	@if [ -f "$(FFMPEG_ABS)/LICENSE.txt" ] && grep -q "LESSER GENERAL PUBLIC LICENSE" "$(FFMPEG_ABS)/LICENSE.txt"; then \
        echo "    OK  LGPL LICENSE.txt"; \
    else \
        echo "    MISSING  LGPL LICENSE.txt"; \
    fi
	@echo "========================================="
	@echo "  SDL2 / SDL2_ttf:"
	@if pkg-config --exists sdl2 2>/dev/null; then \
        echo "    OK  SDL2 $$(pkg-config --modversion sdl2)"; \
    else \
        echo "    NOT FOUND via pkg-config (may still link if installed)"; \
    fi
	@if pkg-config --exists SDL2_ttf 2>/dev/null; then \
        echo "    OK  SDL2_ttf $$(pkg-config --modversion SDL2_ttf)"; \
    else \
        echo "    NOT FOUND  SDL2_ttf  <-- required for the GUI (app)"; \
    fi
	@if [ -f "$(BINDIR)/SDL2.dll" ] && grep -aq "sdl2-compat" "$(BINDIR)/SDL2.dll"; then \
        if [ -f "$(BINDIR)/SDL3.dll" ]; then \
            echo "    OK  SDL3.dll (loaded at runtime by sdl2-compat)"; \
        else \
            echo "    MISSING  SDL3.dll  <-- SDL2.dll is sdl2-compat; app.exe will not start"; \
        fi; \
    fi
	@echo "========================================="
	@echo "  libcurl (POSIX updater, app only):"
	@if [ "$(PLATFORM)" = "windows" ]; then \
        echo "    N/A  Windows uses WinHTTP"; \
    elif pkg-config --exists libcurl 2>/dev/null; then \
        echo "    OK  libcurl $$(pkg-config --modversion libcurl)"; \
    elif [ "$(PLATFORM)" = "macos" ]; then \
        echo "    OK  system libcurl (macOS SDK)"; \
    elif [ -f /usr/include/curl/curl.h ] || [ -f /usr/include/*/curl/curl.h ]; then \
        echo "    OK  libcurl headers (no pkg-config)"; \
    else \
        echo "    NOT FOUND  libcurl headers  <-- required for the update check"; \
    fi
	@echo "========================================="

# Linux release packages: portable rebuild + tar.gz + .deb + SHA256SUMS.
# Deliberately has no prerequisites: the script runs "make clean" itself so a
# host-specific -march=native build can never leak into a package.
ifeq ($(PLATFORM),linux)
package-linux:
	bash scripts/release/package-linux.sh
else
package-linux:
	@echo "package-linux is Linux-only (needs patchelf + dpkg-deb); use the release CI on Windows"; exit 1
endif

install-deps:
	@echo "Installing dependencies..."
	@if command -v apt-get >/dev/null 2>&1; then \
        sudo apt-get update && \
        sudo apt-get install -y g++ make libx11-dev libxrandr-dev libsdl2-dev libsdl2-ttf-dev \
            libxtst6 libxi-dev libxfixes-dev \
            libcurl4-openssl-dev; \
	elif command -v dnf >/dev/null 2>&1; then \
        sudo dnf install -y gcc-c++ make libX11-devel libXrandr-devel SDL2-devel SDL2_ttf-devel \
            libXtst libXi-devel libXfixes-devel libcurl-devel; \
	elif command -v yum >/dev/null 2>&1; then \
        sudo yum install -y gcc-c++ make libX11-devel libXrandr-devel SDL2-devel SDL2_ttf-devel \
            libXtst libXi-devel libXfixes-devel libcurl-devel; \
	elif command -v pacman >/dev/null 2>&1; then \
        if [ -n "$$MINGW_PACKAGE_PREFIX" ]; then \
            pacman -S --needed --noconfirm \
                "$${MINGW_PACKAGE_PREFIX}-gcc" make \
                "$${MINGW_PACKAGE_PREFIX}-pkgconf" \
                "$${MINGW_PACKAGE_PREFIX}-SDL2" \
                "$${MINGW_PACKAGE_PREFIX}-SDL2_ttf"; \
        else \
            sudo pacman -S --needed --noconfirm gcc make libx11 libxrandr sdl2 sdl2_ttf libxtst libxi libxfixes curl; \
        fi; \
	elif command -v brew >/dev/null 2>&1; then \
        brew install sdl2 sdl2_ttf; \
	else \
        echo "Unsupported package manager.  Install manually:"; \
        echo "  g++ / clang++ (C++17)"; \
        echo "  libX11-dev  (Linux screen capture / stitch target)"; \
        echo "  libxrandr-dev  (Linux receiver display-size probe)"; \
        echo "  libXtst6 or libXtst  (Linux stitch target, loaded at runtime)"; \
        echo "  libXi-devel libXfixes-devel  (Linux stitch controller)"; \
        echo "  libSDL2-dev"; \
        echo "  libSDL2-ttf-dev  (GUI launcher)"; \
        echo "  libcurl-dev  (POSIX in-app update check)"; \
        echo "  xclip or wl-clipboard  (Linux clipboard sync; the .deb installs it)"; \
    fi
	@echo "LGPL FFmpeg 共享构建: bash scripts/release/fetch-ffmpeg.sh（make 会自动使用 tmp/ffmpeg-lgpl；勿安装 GPL 版 FFmpeg 开发包）"
	@# Linux clipboard sync (17088) executes xclip/xsel or wl-clipboard at
	@# runtime; neither is a build dependency. Install them best-effort:
	@# some distros only ship them in optional repositories (e.g. xclip in
	@# EPEL), and a missing clipboard tool must not fail the build setup.
	@if [ "$$(uname -s)" = "Linux" ]; then \
	    for pkg in xclip wl-clipboard; do \
	        if command -v apt-get >/dev/null 2>&1; then \
	            sudo apt-get install -y $$pkg >/dev/null 2>&1 || true; \
	        elif command -v dnf >/dev/null 2>&1; then \
	            sudo dnf install -y $$pkg >/dev/null 2>&1 || true; \
	        elif command -v yum >/dev/null 2>&1; then \
	            sudo yum install -y $$pkg >/dev/null 2>&1 || true; \
	        elif command -v pacman >/dev/null 2>&1; then \
	            sudo pacman -S --needed --noconfirm $$pkg >/dev/null 2>&1 || true; \
	        fi; \
	    done; \
	fi
	@echo "Done"

help:
	@echo ""
	@echo "  Mivara (幻屏)"
	@echo ""
	@echo "BUILD:"
	@echo "  make              Build all (portable, safe to redistribute)"
	@echo "  make NATIVE=1     Local-only host-tuned build (-march=native; never package)"
	@echo "  make sender       Build sender only"
	@echo "  make receiver     Build receiver only"
	@echo "  make app          Build GUI launcher only"
	@echo "  make debug        Build with -g -O0 -DDEBUG"
	@echo "  make clean        Remove build output (build/ and bin/)"
	@echo ""
	@echo "RUN:"
	@echo "  make run          Launch the GUI launcher"
	@echo "  make run-sender   Run sender directly"
	@echo "  make run-receiver Run receiver directly"
	@echo ""
	@echo "SETUP:"
	@echo "  make check        Verify environment, sources"
	@echo "  make install-deps Install all system dependencies"
	@echo "  make help         Show this message"
	@echo ""
	@echo "PACKAGE (Linux host only):"
	@echo "  make package-linux  Build portable tar.gz + .deb in dist/"
	@echo ""
	@echo "SENDER CLI:"
	@echo "  bin/sender [ip] [port] [--mode mirror|extend|stitch]"
	@echo "    --mode skips all interactive prompts (used by the GUI)"
	@echo "    stitch = software KVM (keyboard+mouse only, no video); controller/target Windows/Linux-X11"
