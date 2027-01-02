CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
IROH ?= 1

# Honor cross-compiler targets (including clang --target) before probing the host.
TARGET_TRIPLE ?= $(shell $(CC) $(CPPFLAGS) $(CFLAGS) -dumpmachine 2>/dev/null)
TARGET_PARTS := $(subst -, ,$(or $(TARGET_OS),$(SYSTEM),$(TARGET_TRIPLE),$(UNAME_S),$(shell uname -s)))
ifneq ($(filter linux% Linux android% Android,$(TARGET_PARTS)),)
SYSTEM := Linux
PLATFORM_DIR := linux
else ifneq ($(filter darwin% Darwin macos% macOS,$(TARGET_PARTS)),)
SYSTEM := Darwin
PLATFORM_DIR := darwin
else ifneq ($(filter %BSD bsd freebsd% openbsd% netbsd% dragonfly% DragonFly,$(TARGET_PARTS)),)
SYSTEM := BSD
PLATFORM_DIR := bsd
else
$(error Unsupported target OS: $(TARGET_PARTS))
endif

ifeq ($(SYSTEM),Darwin)
SHLIB_EXT := dylib
VT_RPATH := -Wl,-rpath,@loader_path/ghostty-vt/lib -Wl,-rpath,@loader_path/../ghostty-vt/lib
else
SHLIB_EXT := so
VT_RPATH := -Wl,-rpath,'$$ORIGIN/ghostty-vt/lib:$$ORIGIN/../ghostty-vt/lib'
ANDROID_HOST := $(or $(TERMUX_VERSION),$(__ANDROID__),$(filter /data/data/com.termux/%,$(PREFIX) $(prefix)),\
                     $(filter Android android%,$(TARGET_PARTS) $(shell uname -o 2>/dev/null)))
ifeq ($(ANDROID_HOST),)
PTY_LIBS := -lutil
endif
endif

# Override LUA_PKG to select a specific Lua installation.
ifndef LUA_PKG
LUA_PKG := $(shell for pkg in lua lua5.4 lua-5.4 lua5.3 luajit; do \
	$(PKG_CONFIG) --exists $$pkg 2>/dev/null && { echo $$pkg; break; }; done)
endif
LUA_CFLAGS := $(if $(LUA_PKG),$(shell $(PKG_CONFIG) --cflags $(LUA_PKG)))
LUA_LIBS := $(if $(LUA_PKG),$(shell $(PKG_CONFIG) --libs $(LUA_PKG)))

N2T_PACKAGES := liblz4 libzstd libsodium
N2T_LIB_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(N2T_PACKAGES) 2>/dev/null) -pthread
N2T_LIB_LIBS := $(shell $(PKG_CONFIG) --libs $(N2T_PACKAGES) 2>/dev/null) -pthread
ifneq ($(ANDROID_HOST),)
N2T_LIB_LIBS += -landroid-spawn
endif

WARNINGS := -Wall -Wextra -Wpedantic
INCLUDES := -Iserver -Iprotocol -Ilibn2t -Iplatform -isystem thirdparty $(LUA_CFLAGS)
SANITIZERS := -fsanitize=address,undefined -fno-omit-frame-pointer

BUILD_DIR := build
OBJ_DIR := $(BUILD_DIR)/obj
CONFIG := $(BUILD_DIR)/config.stamp
TEST_DIR := tests/bin

# Mirror source paths so separate programs and plugins can reuse the object rule.
objects = $(patsubst %.c,$(OBJ_DIR)/%.o,$(1))
N2T_LIB := $(BUILD_DIR)/libn2t.a
CORE_LIB := $(BUILD_DIR)/libn2t-core.a
PLATFORM_SRCS := $(wildcard platform/posix/*.c platform/$(PLATFORM_DIR)/*.c)
CORE_OBJS := $(call objects,protocol/n2t_proto.c $(wildcard libn2t/*.c) $(PLATFORM_SRCS))
ifndef N2T_SERVER_ONLY
CORE_OBJS += $(call objects,thirdparty/utf8proc/utf8proc.c)
WIDGET_OBJ := $(call objects,plugins/imgui/n2t_ui.c)
endif
N2T_OBJS := $(CORE_OBJS) $(WIDGET_OBJ)
SERVER_OBJS := $(call objects,$(wildcard server/*.c))
GUI_OBJS := $(call objects,$(wildcard gui/*.c gui/wasm/*.c))
PICKER_OBJS := $(call objects,$(filter-out %/main.c,$(wildcard plugins/picker/*.c)))
PLUGIN_OBJS := $(call objects,$(wildcard plugins/*.c plugins/*/*.c examples/*/*.c))
CEF_INCLUDE ?= /usr/include/cef
CEF_LIB ?= /usr/lib/cef
CEF_API_VERSION ?= 15800
HAVE_CEF := $(and $(wildcard $(CEF_INCLUDE)/include/capi/cef_app_capi.h),$(wildcard $(CEF_LIB)/libcef.so))
TEST_SRCS := $(wildcard tests/test_*.c) tests/replay_zstd.c
ifeq ($(HAVE_CEF),)
TEST_SRCS := $(filter-out tests/test_web.c,$(TEST_SRCS))
endif
WL_PKGS := wayland-server wayland-protocols xkbcommon pixman-1
HAVE_KEYMAP := $(shell $(PKG_CONFIG) --exists xkbcommon && echo yes)
ifdef HAVE_KEYMAP
$(OBJ_DIR)/tests/test_keymap.o: private DEP_CFLAGS += $(shell $(PKG_CONFIG) --cflags xkbcommon)
$(TEST_DIR)/test_keymap: private DEP_LIBS += $(shell $(PKG_CONFIG) --libs xkbcommon)
else
TEST_SRCS := $(filter-out tests/test_keymap.c,$(TEST_SRCS))
endif
ifeq ($(SYSTEM),Linux)
HAVE_WL := $(shell $(PKG_CONFIG) --exists $(WL_PKGS) && echo yes)
else
TEST_SRCS := $(filter-out tests/test_x11.c tests/test_x11_input.c,$(TEST_SRCS))
endif
HAVE_WL_TEST := $(and $(HAVE_WL),$(shell $(PKG_CONFIG) --exists wayland-client && echo yes))
ifndef HAVE_WL_TEST
TEST_SRCS := $(filter-out tests/test_wl.c,$(TEST_SRCS))
endif
HAVE_GUI_WAYLAND_SCROLL := $(shell $(PKG_CONFIG) --atleast-version=1.22 wayland-client 2>/dev/null && echo yes)
ifndef HAVE_GUI_WAYLAND_SCROLL
TEST_SRCS := $(filter-out tests/test_wayland_scroll.c,$(TEST_SRCS))
endif
TEST_OBJS := $(call objects,$(TEST_SRCS)) $(OBJ_DIR)/tests/test_picker_integration.o
$(GUI_OBJS) $(PLUGIN_OBJS) $(TEST_OBJS): private DEP_CFLAGS += -Igui -Iplugins/term -Iplugins/imgui
# Some assertions perform test setup, including in release builds.
$(TEST_OBJS): private override CFLAGS += -UNDEBUG
TESTS := $(patsubst $(OBJ_DIR)/tests/%.o,$(TEST_DIR)/%,$(TEST_OBJS))

.PHONY: all test check-ci asan clean gen docs cloc check-deps check-program-deps check-lua FORCE
.DEFAULT_GOAL := all

# Leave sandbox skips disabled unless the caller opts in.
ifdef N2T_ALLOW_SANDBOX_SKIP
export N2T_ALLOW_SANDBOX_SKIP
endif

test_setup = set -e; cfg=$$(mktemp -d); trap 'rm -rf "$$cfg"' EXIT; \
	for v in $$(env | sed -n 's/^\(N2T_[A-Za-z0-9_]*\)=.*/\1/p'); do \
		[ "$$v" = N2T_ALLOW_SANDBOX_SKIP ] || unset "$$v"; \
	done; \
	export XDG_CONFIG_HOME="$$cfg" XDG_STATE_HOME="$$cfg"

.PHONY: test_platform
test_platform: $(TEST_DIR)/test_platform
	$<

$(TEST_DIR)/test_term: | $(BUILD_DIR)/n2t-term
# GNU make still runs recursive recipes under -n, -q and -t.
dry_run = $(strip $(foreach flag,n q t,$(findstring $(flag),$(firstword -$(MAKEFLAGS)))))

test: all
	@$(if $(dry_run),exit 0;) set -e; failed=; \
	for t in $(CLI_VIDEO_TEST) $(TEST_AUX); do \
		echo "Running $$t"; \
		$(MAKE) --no-print-directory "$$t" CLI_VIDEO_TEST= || failed="$$failed $$t"; \
	done; \
	$(test_setup); \
	for t in $(TESTS); do echo "Running $$t"; \
		case "$$t" in \
			*/test_term) "$$t" "$(BUILD_DIR)/n2t-term" ;; \
			*/test_picker_integration) N2T_FOLDER_ROOTS="$$cfg" "$$t" "$(BUILD_DIR)/n2t-picker" ;; \
			*/test_tabs_plugin) "$$t" "$(BUILD_DIR)/n2t-tabs" "$(BUILD_DIR)/n2t-picker" ;; \
			*) "$$t" ;; \
		esac || failed="$$failed $$t"; \
	done; \
	if [ -n "$$failed" ]; then printf 'Failed tests:%s\n' "$$failed" >&2; exit 1; fi

# Keep instrumented binaries separate from regular builds.
asan:
	$(MAKE) test BUILD_DIR=build/asan TEST_DIR=build/asan CFLAGS="$(CFLAGS) -O1 $(SANITIZERS)"

check-lua:
	@command -v $(PKG_CONFIG) >/dev/null 2>&1 || { \
		echo "Missing required tool: $(PKG_CONFIG)" >&2; exit 1; }
	@$(PKG_CONFIG) --exists $(LUA_PKG) 2>/dev/null || { \
		echo "Missing required pkg-config package: lua (or lua5.4 / lua5.3 / luajit; or set LUA_PKG)" >&2; exit 1; }

check-deps: check-lua
	@missing=""; \
	for p in $(N2T_PACKAGES); do \
		$(PKG_CONFIG) --exists "$$p" 2>/dev/null || missing="$$missing $$p"; \
	done; \
	if [ -n "$$missing" ]; then \
		echo "Missing required pkg-config packages:$$missing" >&2; exit 1; \
	fi

PROGRAM_PKGS := $(N2T_PACKAGES) jsoncpp sdl3 sdl3-ttf libpng poppler-glib cairo
check-program-deps: check-deps
	@missing_tools=""; missing_pkgs=""; \
	for t in $(CC) $(CXX) $(if $(filter 1,$(IROH)),cargo rustc); do \
		command -v "$$t" >/dev/null 2>&1 || missing_tools="$$missing_tools $$t"; \
	done; \
	if [ ! -f "$(VT_LIB)" ] && ! command -v zig >/dev/null 2>&1; then \
		missing_tools="$$missing_tools zig"; \
	fi; \
	for p in $(PROGRAM_PKGS); do \
		$(PKG_CONFIG) --exists "$$p" 2>/dev/null || missing_pkgs="$$missing_pkgs $$p"; \
	done; \
	if [ -n "$$missing_tools$$missing_pkgs" ]; then \
		[ -n "$$missing_tools" ] && echo "Missing required tools:$$missing_tools" >&2; \
		[ -n "$$missing_pkgs" ] && echo "Missing required pkg-config packages:$$missing_pkgs" >&2; \
		echo "See README.md for install commands (or build headless with: make core)." >&2; \
		exit 1; \
	fi

# Preserve the timestamp when the effective build configuration is unchanged.
CONFIG_VARS := CC AR CPPFLAGS INCLUDES CFLAGS LUA_PKG LDFLAGS LDLIBS LUA_LIBS \
	N2T_LIB_CFLAGS N2T_LIB_LIBS CORE_OBJS
FORCE:

$(CONFIG): FORCE | check-deps
	@mkdir -p $(@D)
	@printf '%s\n' $(foreach v,$(CONFIG_VARS),'$(v)=$(subst ','"'"',$($(v)))') > $@.tmp
	@if cmp -s $@.tmp $@; then $(RM) $@.tmp; else mv $@.tmp $@; fi

$(OBJ_DIR)/%.o: %.c Makefile $(CONFIG)
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(DEP_CFLAGS) $(INCLUDES) $(N2T_LIB_CFLAGS) -std=gnu11 $(WARNINGS) $(CFLAGS) \
		-MD -MP -MF $(@:.o=.d) -c $< -o $@

# Recreate the archive so removed sources cannot leave stale members.
$(N2T_LIB): $(N2T_OBJS)
$(CORE_LIB): $(CORE_OBJS)
$(CORE_LIB) $(N2T_LIB):
	$(RM) $@
	$(AR) rcs $@ $^

# Static archives follow the objects that reference them.
SERVER_CORE := $(filter-out %/main.o,$(SERVER_OBJS))
GUI_CORE := $(filter-out %/main.o,$(GUI_OBJS))
GHOSTTY ?= $(abspath $(BUILD_DIR)/ghostty-vt)
VT_LIB := $(GHOSTTY)/lib/libghostty-vt.$(SHLIB_EXT)
$(VT_LIB):
	cd thirdparty/ghostty && zig build -Demit-lib-vt -Doptimize=ReleaseFast --prefix "$(abspath $(GHOSTTY))"

$(OBJ_DIR)/plugins/term/vt_backend.o $(OBJ_DIR)/plugins/term/vt_images.o $(OBJ_DIR)/plugins/term/n2t_term.o: $(VT_LIB)
$(OBJ_DIR)/plugins/term/vt_backend.o $(OBJ_DIR)/plugins/term/vt_images.o $(OBJ_DIR)/plugins/term/n2t_term.o: private DEP_CFLAGS += -I$(GHOSTTY)/include
$(OBJ_DIR)/plugins/term/vt_backend.o: private DEP_CFLAGS += $(shell $(PKG_CONFIG) --cflags libpng)
$(OBJ_DIR)/plugins/image/%.o $(OBJ_DIR)/tests/test_files.o $(OBJ_DIR)/tests/test_image.o: private DEP_CFLAGS += -DN2T_HAVE_LIBPNG $(shell $(PKG_CONFIG) --cflags libpng)
$(OBJ_DIR)/gui/%.o $(OBJ_DIR)/tests/test_gui.o: private DEP_CFLAGS += $(shell $(PKG_CONFIG) --cflags sdl3 sdl3-ttf)

CONFIG_VARS += HAVE_GUI_WAYLAND_SCROLL
ifdef HAVE_GUI_WAYLAND_SCROLL
$(OBJ_DIR)/tests/test_wayland_scroll.o: private DEP_CFLAGS += $(shell $(PKG_CONFIG) --cflags sdl3 wayland-client)
$(TEST_DIR)/test_wayland_scroll: $(OBJ_DIR)/gui/n2t_gui_input.o
$(TEST_DIR)/test_wayland_scroll: private DEP_LIBS += $(shell $(PKG_CONFIG) --libs sdl3 wayland-client)
$(OBJ_DIR)/gui/n2t_gui_wayland_scroll.o: private DEP_CFLAGS += -DN2T_GUI_WAYLAND_SCROLL $(shell $(PKG_CONFIG) --cflags wayland-client)
$(TEST_DIR)/test_gui $(BUILD_DIR)/n2t-gui: private DEP_LIBS += $(shell $(PKG_CONFIG) --libs wayland-client)
endif

FONTCONFIG_LIBS = $(shell $(PKG_CONFIG) --libs fontconfig 2>/dev/null)
SDL_LIBS = $(shell $(PKG_CONFIG) --libs sdl3 sdl3-ttf) $(FONTCONFIG_LIBS) $(GPU_VIEWER_LIBS)
FONTCONFIG_STAMP := $(BUILD_DIR)/fontconfig.stamp
$(FONTCONFIG_STAMP): FORCE
	@mkdir -p $(@D)
	@echo '$(FONTCONFIG_LIBS)' > $@.tmp
	@if cmp -s $@.tmp $@; then $(RM) $@.tmp; else mv $@.tmp $@; fi
RENDER_OBJS := $(OBJ_DIR)/gui/n2t_gui_render.o $(OBJ_DIR)/tests/test_gui.o
$(RENDER_OBJS): $(FONTCONFIG_STAMP)
$(RENDER_OBJS): private DEP_CFLAGS += $(if $(FONTCONFIG_LIBS),-DN2T_HAVE_FONTCONFIG $(shell $(PKG_CONFIG) --cflags fontconfig))
VT_DEPS = -lghostty-vt $(PTY_LIBS) $(shell $(PKG_CONFIG) --libs libpng)
VT_LIBS = -L$(GHOSTTY)/lib -Wl,-rpath,$(GHOSTTY)/lib $(VT_DEPS)
$(addprefix $(TEST_DIR)/,test_server test_client_sdk test_scene_session test_pubsub_sharing test_tui replay_zstd): $(SERVER_CORE)
ifeq ($(SYSTEM),Linux)
$(TEST_DIR)/test_server: private DEP_LIBS += -Wl,--wrap=getsockopt -Wl,--wrap=clock_gettime
$(TEST_DIR)/test_gui: $(filter-out %/n2t_config.o %/n2t_server_entry.o,$(SERVER_CORE)) $(OBJ_DIR)/tests/gui_server_config.o
$(TEST_DIR)/test_server_pressure: $(filter-out $(OBJ_DIR)/server/n2t_server.o,$(SERVER_CORE))
$(TEST_DIR)/test_server_pressure: private DEP_LIBS += -Wl,--wrap=calloc
else
# Inject allocation failures only in the pressure test's server and scene code.
$(TEST_DIR)/test_server_pressure: $(filter-out %/n2t_server.o %/n2t_scene.o,$(SERVER_CORE)) $(OBJ_DIR)/tests/pressure_scene.o
$(OBJ_DIR)/tests/pressure_scene.o: server/n2t_scene.c Makefile $(CONFIG)
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(INCLUDES) $(N2T_LIB_CFLAGS) -std=gnu11 $(WARNINGS) $(CFLAGS) \
		-Dcalloc=pressure_calloc -MD -MP -c $< -o $@
-include $(OBJ_DIR)/tests/pressure_scene.d
endif
$(OBJ_DIR)/tests/test_gui.o: private DEP_CFLAGS += -DN2T_GUI_PATH=\"$(abspath $(BUILD_DIR)/n2t-gui)\"
$(TEST_DIR)/test_gui: $(GUI_CORE) | $(BUILD_DIR)/n2t-gui
$(TEST_DIR)/test_gui $(BUILD_DIR)/n2t-gui: private DEP_LIBS += $(SDL_LIBS)
$(TEST_DIR)/test_vt_backend: $(OBJ_DIR)/plugins/term/vt_backend.o $(OBJ_DIR)/plugins/term/vt_images.o
$(TEST_DIR)/test_vt_backend: private DEP_LIBS += $(VT_LIBS)
$(BUILD_DIR)/n2t-server: $(SERVER_OBJS)
$(BUILD_DIR)/n2t-gui: $(GUI_OBJS)
$(BUILD_DIR)/n2t-demo: $(OBJ_DIR)/examples/demo/demo_c.o
PROGRAMS := $(addprefix $(BUILD_DIR)/n2t-,server gui demo layout)
$(BUILD_DIR)/n2t-layout: $(call objects,$(wildcard examples/layout/*.c))
$(TEST_DIR)/test_layout: $(OBJ_DIR)/examples/layout/layout_tree.o

# Plugin tests share implementation objects with the corresponding executable.
define plugin
$(TEST_DIR)/test_$(1): $(call objects,$(filter-out %/main.c,$(wildcard plugins/$(1)/*.c)))
$(BUILD_DIR)/n2t-$(1): $(call objects,$(wildcard plugins/$(1)/*.c))
$(TEST_DIR)/test_$(1) $(BUILD_DIR)/n2t-$(1): private DEP_LIBS += $(2)
PROGRAMS += $(BUILD_DIR)/n2t-$(1)
endef
$(foreach name,commands nvim board tui,$(eval $(call plugin,$(name))))
.PHONY: test_commands n2t-commands
test_commands: $(TEST_DIR)/test_commands
	$<
n2t-commands: $(BUILD_DIR)/n2t-commands
$(BUILD_DIR)/n2t-commands: $(WIDGET_OBJ)
$(TEST_DIR)/test_commands: | $(BUILD_DIR)/n2t-commands
$(OBJ_DIR)/tests/test_commands.o: private DEP_CFLAGS += -DCOMMANDS_BIN='"$(BUILD_DIR)/n2t-commands"'

$(OBJ_DIR)/plugins/commands/main.o: $(OBJ_DIR)/plugins/commands/manifest.h
$(OBJ_DIR)/plugins/commands/main.o: private DEP_CFLAGS += -I$(@D)
$(OBJ_DIR)/plugins/commands/manifest.h: plugins/commands/commands.n2t.json Makefile
	@mkdir -p $(@D)
	od -An -v -tu1 $< | awk '{for(i=1;i<=NF;i++) printf "%d,\n", $$i}' > $@

$(BUILD_DIR)/n2t-tabs $(TEST_DIR)/test_tabs_plugin: $(WIDGET_OBJ)
$(BUILD_DIR)/n2t-tabs: $(call objects,$(wildcard plugins/tabs/*.c))
PROGRAMS += $(BUILD_DIR)/n2t-tabs
$(TEST_DIR)/test_tabs_plugin: $(OBJ_DIR)/plugins/tabs/tabs_core.o $(SERVER_CORE) | $(BUILD_DIR)/n2t-tabs $(BUILD_DIR)/n2t-picker
.PHONY: n2t-tabs test_tabs_plugin
test_tabs_plugin: $(TEST_DIR)/test_tabs_plugin
	$< "$(BUILD_DIR)/n2t-tabs" "$(BUILD_DIR)/n2t-picker"

$(eval $(call plugin,image))
$(eval $(call plugin,files))
$(TEST_DIR)/test_image $(TEST_DIR)/test_files $(BUILD_DIR)/n2t-image $(BUILD_DIR)/n2t-files: private DEP_LIBS += $(shell $(PKG_CONFIG) --libs libpng)
$(TEST_DIR)/test_files $(BUILD_DIR)/n2t-files: $(OBJ_DIR)/plugins/picker/picker_core.o $(OBJ_DIR)/plugins/image/image_core.o
$(BUILD_DIR)/probe-wl.so $(BUILD_DIR)/probe-x11.so: tests/capture_probe.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEP_CFLAGS) -std=gnu11 -shared -fPIC $< -o $@ -ldl
$(BUILD_DIR)/probe-wl.so: $(CONFIG)

ifdef HAVE_WL
WL_DIR := $(OBJ_DIR)/plugins/wl
WL_STABLE := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable
WL_XML := $(WL_STABLE)/xdg-shell/xdg-shell.xml
PROGRAMS += $(BUILD_DIR)/n2t-wl
$(BUILD_DIR)/n2t-wl: $(WL_DIR)/main.o
WL_DMABUF_PKGS := egl glesv2 gbm libdrm
WL_DMABUF_XML := $(wildcard $(WL_STABLE)/linux-dmabuf/linux-dmabuf-v1.xml)
HAVE_WL_DMABUF := $(if $(WL_DMABUF_XML),$(shell $(PKG_CONFIG) --exists $(WL_DMABUF_PKGS) && echo yes))
CONFIG_VARS += HAVE_WL_DMABUF
ifdef HAVE_WL_DMABUF
GPU_VIEWER_LIBS := $(shell $(PKG_CONFIG) --libs egl glesv2)
$(RENDER_OBJS) $(OBJ_DIR)/gui/main.o: private DEP_CFLAGS += -DN2T_GUI_GPU_LINK $(shell $(PKG_CONFIG) --cflags egl glesv2 libdrm)
$(WL_DIR)/linux-dmabuf-v1-protocol.h $(WL_DIR)/linux-dmabuf-v1-protocol.c $(WL_DIR)/linux-dmabuf-v1-client.h: $(WL_DMABUF_XML)
$(WL_DIR)/wl_dmabuf.o: $(WL_DIR)/linux-dmabuf-v1-protocol.h
$(OBJ_DIR)/tests/test_wl.o: $(WL_DIR)/linux-dmabuf-v1-client.h
$(BUILD_DIR)/probe-wl.so $(WL_DIR)/main.o $(WL_DIR)/wl_dmabuf.o $(OBJ_DIR)/tests/test_wl.o: private DEP_CFLAGS += -DN2T_WL_HAVE_DMABUF $(shell $(PKG_CONFIG) --cflags $(WL_DMABUF_PKGS))
$(BUILD_DIR)/n2t-wl: $(WL_DIR)/wl_dmabuf.o
$(BUILD_DIR)/n2t-wl $(TEST_DIR)/test_wl: $(WL_DIR)/linux-dmabuf-v1-protocol.o
$(BUILD_DIR)/n2t-wl $(TEST_DIR)/test_wl: private DEP_LIBS += $(shell $(PKG_CONFIG) --libs $(WL_DMABUF_PKGS))
endif
$(WL_DIR)/text-input-protocol.h $(WL_DIR)/text-input-protocol.c $(WL_DIR)/text-input-client.h: $(WL_STABLE)/../unstable/text-input/text-input-unstable-v3.xml
$(WL_DIR)/gestures-protocol.h $(WL_DIR)/gestures-protocol.c $(WL_DIR)/gestures-client.h: $(WL_STABLE)/../unstable/pointer-gestures/pointer-gestures-unstable-v1.xml
$(WL_DIR)/xdg-shell-protocol.h $(WL_DIR)/xdg-shell-protocol.c: $(WL_XML)
$(WL_DIR)/viewporter-protocol.h $(WL_DIR)/viewporter-protocol.c: $(WL_STABLE)/viewporter/viewporter.xml
$(WL_DIR)/xdg-shell-protocol.h $(WL_DIR)/viewporter-protocol.h $(WL_DIR)/linux-dmabuf-v1-protocol.h $(WL_DIR)/text-input-protocol.h $(WL_DIR)/gestures-protocol.h:
	@mkdir -p $(@D)
	wayland-scanner server-header $< $@
$(WL_DIR)/xdg-shell-client.h: $(WL_XML)
$(WL_DIR)/xdg-shell-client.h $(WL_DIR)/linux-dmabuf-v1-client.h $(WL_DIR)/text-input-client.h $(WL_DIR)/gestures-client.h:
	@mkdir -p $(@D)
	wayland-scanner client-header $< $@
$(WL_DIR)/xdg-shell-protocol.c $(WL_DIR)/viewporter-protocol.c $(WL_DIR)/linux-dmabuf-v1-protocol.c $(WL_DIR)/text-input-protocol.c $(WL_DIR)/gestures-protocol.c:
	@mkdir -p $(@D)
	wayland-scanner private-code $< $@
$(WL_DIR)/%-protocol.o: $(WL_DIR)/%-protocol.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(shell $(PKG_CONFIG) --cflags wayland-server) -std=c11 -c $< -o $@
$(BUILD_DIR)/n2t-wl: $(WL_DIR)/viewporter-protocol.o
$(WL_DIR)/main.o: $(WL_DIR)/xdg-shell-protocol.h $(WL_DIR)/viewporter-protocol.h $(WL_DIR)/text-input-protocol.h $(WL_DIR)/gestures-protocol.h
$(WL_DIR)/main.o $(WL_DIR)/wl_dmabuf.o: private DEP_CFLAGS += -I$(WL_DIR) $(shell $(PKG_CONFIG) --cflags $(WL_PKGS))
$(BUILD_DIR)/n2t-wl: private DEP_LIBS += $(shell $(PKG_CONFIG) --libs $(WL_PKGS))
$(BUILD_DIR)/n2t-wl $(TEST_DIR)/test_wl: $(WL_DIR)/xdg-shell-protocol.o $(WL_DIR)/text-input-protocol.o $(WL_DIR)/gestures-protocol.o
$(OBJ_DIR)/tests/test_wl.o: $(WL_DIR)/xdg-shell-client.h $(WL_DIR)/text-input-client.h $(WL_DIR)/gestures-client.h
$(OBJ_DIR)/tests/test_wl.o: private DEP_CFLAGS += -I$(WL_DIR) -DBIN_DIR='"$(BUILD_DIR)"' $(shell $(PKG_CONFIG) --cflags wayland-client)
$(TEST_DIR)/test_wl: private DEP_LIBS += $(shell $(PKG_CONFIG) --libs wayland-client)
$(BUILD_DIR)/probe-wl.so: private DEP_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-server)
$(TEST_DIR)/test_wl: $(SERVER_CORE) | $(BUILD_DIR)/probe-wl.so $(BUILD_DIR)/n2t-wl $(BUILD_DIR)/n2t-server
endif

PDF_PKGS := poppler-glib cairo
PDF_CFLAGS = $(patsubst -I%,-isystem %,$(shell $(PKG_CONFIG) --cflags $(PDF_PKGS)))
$(OBJ_DIR)/plugins/pdf/%.o $(OBJ_DIR)/tests/test_pdf.o: private DEP_CFLAGS += $(PDF_CFLAGS)
$(eval $(call plugin,pdf))
.PHONY: check-pdf
check-pdf:
	@$(PKG_CONFIG) --print-errors --exists $(PDF_PKGS)
$(call objects,$(wildcard plugins/pdf/*.c) tests/test_pdf.c): | check-pdf
$(TEST_DIR)/test_pdf $(BUILD_DIR)/n2t-pdf: private DEP_LIBS += $(shell $(PKG_CONFIG) --libs $(PDF_PKGS))
ifneq ($(HAVE_CEF),)
CONFIG_VARS += CEF_INCLUDE CEF_API_VERSION CEF_LIB
$(eval $(call plugin,web))
$(OBJ_DIR)/plugins/web/main.o $(OBJ_DIR)/tests/test_web.o: private DEP_CFLAGS += -isystem $(CEF_INCLUDE) -DCEF_API_VERSION=$(CEF_API_VERSION) -DWEB_CEF_DIR='"$(CEF_LIB)"'
$(TEST_DIR)/test_web $(BUILD_DIR)/n2t-web: private DEP_LIBS += -L$(CEF_LIB) -Wl,-rpath,$(CEF_LIB) -lcef
endif
$(BUILD_DIR)/n2t-picker $(TEST_DIR)/test_picker $(TEST_DIR)/test_picker_integration: $(WIDGET_OBJ)
$(BUILD_DIR)/n2t-picker: $(OBJ_DIR)/plugins/tabs/tabs_core.o
$(TEST_DIR)/test_picker $(TEST_DIR)/test_picker_integration: $(OBJ_DIR)/plugins/picker/picker_core.o
$(TEST_DIR)/test_picker_integration: $(OBJ_DIR)/plugins/picker/catalog.o $(SERVER_CORE) | $(BUILD_DIR)/n2t-picker
$(OBJ_DIR)/tests/test_picker_integration.o: tests/test_picker.c Makefile $(CONFIG)
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(DEP_CFLAGS) $(INCLUDES) $(N2T_LIB_CFLAGS) -std=gnu11 $(WARNINGS) $(CFLAGS) \
		-DN2T_PICKER_INTEGRATION -MD -MP -c $< -o $@
$(BUILD_DIR)/n2t-picker: $(PICKER_OBJS) $(OBJ_DIR)/plugins/picker/main.o
PROGRAMS += $(BUILD_DIR)/n2t-picker
$(eval $(call plugin,term))
$(TEST_DIR)/test_term: private DEP_LIBS += $(VT_LIBS)
# The CLI stages the same binary one directory below the standalone program.
$(BUILD_DIR)/n2t-term: private DEP_LIBS += -L$(GHOSTTY)/lib $(VT_RPATH) $(VT_DEPS)

PLUGIN_STAGE := $(BUILD_DIR)/plugins
RELEASE_PLUGINS := sdl tui term tabs default-picker commands board image
LINUX_PLUGINS := wl x11
DEV_PLUGINS := nvim pdf files web
PLUGIN_NAMES := $(RELEASE_PLUGINS) $(LINUX_PLUGINS) $(DEV_PLUGINS)
PLUGIN_MANIFESTS := gui/sdl.n2t.json plugins/picker/default-picker.n2t.json \
	$(foreach name,$(filter-out sdl tui default-picker,$(PLUGIN_NAMES)),plugins/$(name)/$(name).n2t.json)
STAGED_MANIFESTS = $(addprefix $(PLUGIN_STAGE)/,tui.n2t.json $(notdir $(PLUGIN_MANIFESTS)))
STAGED_BINS = $(patsubst $(PLUGIN_STAGE)/%.n2t.json,$(PLUGIN_STAGE)/n2t-%,$(STAGED_MANIFESTS))
STAGED_PLUGINS = $(STAGED_BINS) $(STAGED_MANIFESTS)
ALL_STAGED := $(STAGED_PLUGINS)

# The benchmark snapshot contains only the server and SDK sources.
ifndef N2T_SERVER_ONLY
-include plugins/connect/connect.mk
ifeq ($(SYSTEM),Linux)
-include plugins/x11/x11.mk
else
PLUGIN_MANIFESTS := $(filter-out plugins/x11/%,$(PLUGIN_MANIFESTS))
endif
programs: plugins/connect/connect.mk $(BUILD_DIR)/n2t-connect
# Stage only executable/manifest pairs, separate from helpers and mixed build outputs.
ifeq ($(HAVE_CEF),)
PLUGIN_MANIFESTS := $(filter-out plugins/web/%,$(PLUGIN_MANIFESTS))
endif
ifndef HAVE_WL
PLUGIN_MANIFESTS := $(filter-out plugins/wl/%,$(PLUGIN_MANIFESTS))
endif
OBSOLETE_PLUGINS := $(filter-out $(STAGED_PLUGINS),$(ALL_STAGED))

# Package only the selected pairs, even when programs staged extra development plugins.
ifeq ($(SYSTEM),Linux)
STAGED_LINUX_PLUGINS = $(foreach name,$(LINUX_PLUGINS),$(if $(wildcard $(PLUGIN_STAGE)/$(name).n2t.json),$(name)))
endif
.PHONY: install-release-plugins
install-release-plugins:
	@set -e; : "$${DESTDIR:?missing plugin destination}"; \
	for name in $(RELEASE_PLUGINS) $(STAGED_LINUX_PLUGINS); do \
		install -m644 "$(PLUGIN_STAGE)/$$name.n2t.json" "$$DESTDIR/"; \
		install -m755 "$(PLUGIN_STAGE)/n2t-$$name" "$$DESTDIR/"; \
	done

$(PLUGIN_STAGE)/n2t-sdl: $(BUILD_DIR)/n2t-gui
$(PLUGIN_STAGE)/tui.n2t.json: plugins/tui/plugin.json
$(PLUGIN_STAGE)/n2t-default-picker: $(BUILD_DIR)/n2t-picker
$(filter-out $(PLUGIN_STAGE)/n2t-sdl $(PLUGIN_STAGE)/n2t-default-picker,$(STAGED_BINS)): $(PLUGIN_STAGE)/%: $(BUILD_DIR)/%
$(foreach manifest,$(PLUGIN_MANIFESTS),$(eval $(PLUGIN_STAGE)/$(notdir $(manifest)): $(manifest)))
$(STAGED_PLUGINS) $(PLUGIN_STAGE)/n2t-video:
	@mkdir -p $(@D)
	install -m $(if $(filter %.json,$@),644,755) $< $@
programs: $(STAGED_PLUGINS)
ifneq ($(OBSOLETE_PLUGINS),)
	$(RM) $(OBSOLETE_PLUGINS)
endif
n2t-tabs: $(PLUGIN_STAGE)/n2t-tabs $(PLUGIN_STAGE)/tabs.n2t.json
.PHONY: n2t-tui
n2t-tui: $(PLUGIN_STAGE)/n2t-tui $(PLUGIN_STAGE)/tui.n2t.json
include tools/cli/native/cli.mk
$(OBJ_DIR)/server/main.o $(BUILD_DIR)/n2t-video: $(CLI_OBJ)/version.h
$(OBJ_DIR)/server/main.o: private DEP_CFLAGS += -include $(CLI_OBJ)/version.h
$(BUILD_DIR)/n2t-video: private VIDEO_FLAGS += -include $(CLI_OBJ)/version.h
include tools/bench/native/bench.mk
include tests/native/smoke.mk
include tests/native/connect.mk

$(smoke_headless) $(smoke_desktop) smoke-connect smoke-hyprland smoke-viewer-close test-cli-native: $(STAGED_PLUGINS) $(BUILD_DIR)/n2t-connect
TEST_AUX := test-cli-native
ifneq ($(filter test-cli-native,$(TEST_AUX)),)
test: $(addprefix $(TEST_DIR)/,test_cli_native test_pair test_popout)
endif
endif

all: $(TESTS) programs

ifeq ($(IROH),1)
programs: n2t-iroh
endif

.PHONY: n2t-iroh
n2t-iroh:
	cargo build --locked --manifest-path iroh/Cargo.toml --release --package n2t-iroh
	@mkdir -p "$(BUILD_DIR)"
	cp "$(or $(CARGO_TARGET_DIR),iroh/target)/release/n2t-iroh" "$(BUILD_DIR)/n2t-iroh"

.PHONY: core term headless-apps programs
CORE_PROGRAMS := $(BUILD_DIR)/n2t-server
core: $(BUILD_DIR)/n2t $(CORE_PROGRAMS) $(BUILD_DIR)/n2t_config.lua
term headless-apps: core n2t-tui $(PLUGIN_STAGE)/n2t-term $(PLUGIN_STAGE)/term.n2t.json
programs: | check-program-deps
programs: $(PROGRAMS) $(BUILD_DIR)/n2t
$(TESTS): $(TEST_DIR)/%: $(OBJ_DIR)/tests/%.o
$(CORE_PROGRAMS): $(CORE_LIB)
$(TESTS) $(filter-out $(CORE_PROGRAMS),$(PROGRAMS)): $(N2T_LIB)
$(TESTS) $(PROGRAMS):
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(LDFLAGS) $(filter %.o %.a,$^) -o $@ $(LDLIBS) $(DEP_LIBS) $(N2T_LIB_LIBS) $(LUA_LIBS) -lm

OBJS := $(OBJ_DIR)/tools/n2t_bridge.o $(TEST_OBJS) $(N2T_OBJS) $(SERVER_OBJS) $(GUI_OBJS) $(filter-out $(N2T_OBJS),$(PLUGIN_OBJS))
-include $(wildcard $(OBJS:.o=.d))

# Use only the Emscripten sysroot for the browser link.
.PHONY: wasm
wasm:
	@set -eu; : "$${WASM_PREFIX:?Set WASM_PREFIX to the wasm32 dependency prefix}" "$${FONT:?Set FONT to a monospace TTF}"; \
	unset PKG_CONFIG_PATH; \
	export PKG_CONFIG_LIBDIR="$$WASM_PREFIX/lib/pkgconfig:$$WASM_PREFIX/share/pkgconfig"; \
	deps="sdl3-ttf sdl3 liblz4 libzstd"; \
	$(PKG_CONFIG) --print-errors --exists $$deps; \
	mkdir -p "$(BUILD_DIR)/wasm"; \
	emcc -std=gnu11 -O3 -Igui -Iplugins/imgui -Ithirdparty -Ilibn2t -Iprotocol -Iplatform $$($(PKG_CONFIG) --cflags $$deps) \
		gui/main.c gui/n2t_gui_input.c gui/n2t_gui_render.c gui/wasm/n2t_wasm_ws.c \
		libn2t/n2t_frame.c libn2t/n2t_ring.c libn2t/n2t_draw.c libn2t/n2t_compress.c \
		libn2t/n2t_shm.c platform/posix/buffer.c protocol/n2t_proto.c thirdparty/utf8proc/utf8proc.c \
		$$($(PKG_CONFIG) --static --libs $$deps) -lwebsocket.js -lm \
		-sALLOW_MEMORY_GROWTH=1 -sMAX_WEBGL_VERSION=2 -sEXIT_RUNTIME=1 \
		--preload-file "$$FONT@/mono.ttf" -o "$(BUILD_DIR)/wasm/n2t-gui.js"
	cp gui/wasm/index.html "$(BUILD_DIR)/wasm/"
	cp LICENSE LICENSE.LGPL LICENSING.md "$(BUILD_DIR)/wasm/"
	cp thirdparty/utf8proc/LICENSE.md "$(BUILD_DIR)/wasm/utf8proc-LICENSE.md"

cloc:
	printf '%s\n' "$(abspath $(BUILD_DIR))" "$(abspath $(TEST_DIR))" | \
	cloc --exclude-list-file=/dev/stdin --autoconf --exclude-ext=md,patch \
		--exclude-dir=bin,build,deps,vendor,thirdparty,node_modules,.cache,.zig-cache,zig-out,zig-pkg \
		Makefile contrib gui libn2t plugins protocol/n2t.json server tests tools

gen:
ifdef GEN_ARGS
	tools/n2t-gen $(GEN_ARGS)
else
	@set -e; for lang in c lua zig; do \
		tools/n2t-gen --lang "$$lang" protocol/n2t.json --out protocol/; \
	done
endif

DOC_SOURCES := $(wildcard docs/paper/n2t-paper.typ docs/rfc/n2t-protocol.typ)
docs:
	@set -e; for src in $(DOC_SOURCES); do \
		mkdir -p $(BUILD_DIR)/docs; \
		typst compile --root . "$$src" "$(BUILD_DIR)/docs/$$(basename "$$src" .typ).pdf"; \
	done

DOC_COMMIT_FILES := README.md ROADMAP.md CONTRIBUTING.md \
	docs/product.md docs/guide.md docs/expected-behavior.md docs/research.md \
	docs/pipelines.md docs/remote-game-benchmark.md docs/remote-game-streaming.md \
	docs/code-size.md docs/endurance.md docs/gpu-coverage.md \
	docs/recovery-audit.md docs/recovery-review.md docs/stabilization.md \
	docs/paper/codec-comparison.typ docs/paper/sdk-results.typ docs/paper/refs.bib \
	docs/paper/bench-results/codec-comparison.json docs/paper/bench-results/sdkbench.json \
	docs/paper/bench-results/pathbench.json docs/paper/bench-results/gpu-fixed.json \
	docs/paper/bench-results/p7.2-benchmark.json docs/paper/bench-results/p7.2-ssh-benchmark.json \
	docs/paper/bench-results/visible-fills.json \
	docs/paper/n2t-paper.typ docs/paper/n2t-paper.pdf \
	docs/rfc/n2t-protocol.typ docs/rfc/n2t-protocol.pdf \
	gui/wasm/README.md plugins/web/README.md thirdparty/README.md \
	tools/bench/README.md \
	site .github/workflows/release.yml

.PHONY: commit
commit:
	git add -- $(DOC_COMMIT_FILES)
	git commit --only -e -- $(DOC_COMMIT_FILES)

.PHONY: test-gen smoke smoke-web smoke-viewer-close
test-gen:
	sh tests/test_gen.sh
	lua tests/test_bindings.lua
	zig test protocol/n2t_proto.zig

$(TEST_DIR)/smoke_host: $(OBJ_DIR)/tests/smoke_host.o
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(LDFLAGS) $< -o $@ $(LDLIBS) $(LUA_LIBS) -lm

-include $(OBJ_DIR)/tests/smoke_host.d

smoke_setup = set -e; dir=$$(mktemp -d /tmp/n2t-smoke.XXXXXXXX); trap 'rm -rf -- "$$dir"' EXIT

smoke: programs docs $(TEST_DIR)/smoke_host
	@$(smoke_setup); \
	"$(TEST_DIR)/smoke_host" tests/smoke_plugins.lua "$(abspath $(BUILD_DIR))" "$$dir"

smoke-web: $(BUILD_DIR)/n2t-web $(BUILD_DIR)/n2t-server $(TEST_DIR)/smoke_host
	@$(smoke_setup); status=0; \
	CHROME_DEVEL_SANDBOX="$(CEF_LIB)/chrome-sandbox" xvfb-run $(smoke_display) \
		"$(TEST_DIR)/smoke_host" tests/smoke_web.lua "$(abspath $(BUILD_DIR))" "$$dir" 2>"$$dir/stderr" || status=$$?; \
	awk '/stack smashing detected/ {bad=1} {print} END {if (bad) exit 1}' "$$dir/stderr" >&2; \
	exit "$$status"

smoke-viewer-close: $(BUILD_DIR)/n2t $(addprefix $(BUILD_DIR)/n2t-,server gui board files)
	bash tests/test_viewer_close.sh "$(BUILD_DIR)"

# Frozen releases live under build/dist. Only remove generated outputs.
clean:
	$(RM) -r $(OBJ_DIR) $(CONFIG) $(FONTCONFIG_STAMP) $(CORE_LIB) $(N2T_LIB) $(ALL_STAGED) $(PROGRAMS) $(BUILD_DIR)/n2t-web $(TESTS) \
		$(addprefix $(BUILD_DIR)/,asan bench docs ghostty-vt n2t n2t-iroh n2t_config.lua probe-wl.so probe-x11.so wasm) \
		$(addprefix $(BUILD_DIR)/,n2t-video plugins/n2t-video video-helper video-test video-profile game-video) \
		$(addprefix $(TEST_DIR)/,bench native smoke_host test_cli_native test_popout)

.PHONY: test-clean
test-clean:
	@set -e; paths=$$($(MAKE) --no-print-directory -s clean RM=echo); \
	case " $$paths " in *" $(BUILD_DIR)/obj "*) ;; *) exit 1 ;; esac; \
	for file in test_cli_native test_popout; do \
		case " $$paths " in *" $(TEST_DIR)/$$file "*) ;; *) exit 1 ;; esac; \
	done; \
	for file in probe-wl.so probe-x11.so n2t-video plugins/n2t-video video-helper video-test video-profile game-video; do \
		case " $$paths " in *" $(BUILD_DIR)/$$file "*) ;; *) exit 1 ;; esac; \
	done; \
	for path in $$paths; do case "$$path" in \
		"$(BUILD_DIR)"|build|build/dist*|"$(BUILD_DIR)"/dist*) exit 1 ;; \
		"$(BUILD_DIR)"/*) ;; \
		*/n2t-video|*/video-helper|*/video-test|*/video-profile|*/game-video) exit 1 ;; \
	esac; done

.PHONY: package dist
PACKAGE_DIR := $(if $(filter file,$(origin BUILD_DIR)),.,$(BUILD_DIR))
package:
	bash tools/dist.sh package "$(PACKAGE_DIR)"

dist:
	bash tools/dist.sh

VIDEO_PKGS := libavcodec libavutil libswscale
ifeq ($(SYSTEM),Linux)
HAVE_VIDEO := $(shell $(PKG_CONFIG) --exists $(VIDEO_PKGS) && echo yes)
ifdef HAVE_VIDEO
TEST_AUX += test-gui-video test-video
CI_STANDALONE_TESTS := test-video-profile test-game-production test-video-gop
ifeq ($(ANDROID_HOST)$(N2T_SERVER_ONLY),)
ifeq ($(shell command -v zip >/dev/null && command -v unzip >/dev/null && echo yes),yes)
CLI_VIDEO_TEST := test-cli-native-video
test-cli-native: $(CLI_VIDEO_TEST)
endif
endif
endif
.PHONY: test-cli-native-video
test-cli-native-video: $(TEST_DIR)/test_cli_native $(BUILD_DIR)/video-test/auto/n2t-video
	bash tests/native/cli_video.sh $^
.PHONY: n2t-video test-video test-gui-video
n2t-video: $(PLUGIN_STAGE)/n2t-video
$(PLUGIN_STAGE)/n2t-video: $(BUILD_DIR)/n2t-video

$(BUILD_DIR)/video-test/n2t-video: private VIDEO_FLAGS := -DN2T_VIDEO_TEST_ENCODER=SOFTWARE -DN2T_VIDEO_TEST_DECODER=SOFTWARE
$(BUILD_DIR)/video-profile/n2t-video $(BUILD_DIR)/video-profile/video-helper: private VIDEO_FLAGS := -DN2T_VIDEO_PROFILE
$(BUILD_DIR)/video-profile/n2t-video $(BUILD_DIR)/n2t-video $(BUILD_DIR)/video-test/auto/n2t-video $(BUILD_DIR)/video-test/n2t-video: video/main.c libn2t/n2t_video_internal.h libn2t/n2t_video.h protocol/n2t_proto.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(WARNINGS) -Ilibn2t -Iprotocol $(VIDEO_FLAGS) $< -o $@ $$($(PKG_CONFIG) --cflags --libs $(VIDEO_PKGS))

$(TEST_DIR)/test_gui: private DEP_LIBS += -Wl,--wrap=n2t_video_is_idr -Wl,--wrap=SDL_RenderPresent -Wl,--wrap=SDL_CreateTexture
.PHONY: bench-gui-video bench-gui-video-auto bench-gui-video-matched
bench-gui-video-matched: $(TEST_DIR)/test_gui $(BUILD_DIR)/n2t-video
	@set -e; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; \
	mkdir "$$dir/auto" "$$dir/lossless"; cp $^ "$$dir/auto"; cp $< "$$dir/lossless"; \
	case "$(PAIR)" in \
	  first) order="lossless auto" ;; \
	  last|"") order="auto lossless" ;; \
	  *) echo 'PAIR must be first or last' >&2; exit 1 ;; \
	esac; status=0; \
	for mode in $$order; do \
	  "$$dir/$$mode/test_gui" matched-$$mode || status=1; \
	done; exit $$status

bench-gui-video-auto: $(TEST_DIR)/test_gui $(BUILD_DIR)/n2t-video
	@set -e; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; \
	cp $^ "$$dir"; \
	case "$(PAIR)" in \
	  "") "$$dir/test_gui" bench-video-auto ;; \
	  first|last) mkdir "$$dir/lossless"; cp $< "$$dir/lossless"; \
	    if test "$(PAIR)" = first; then "$$dir/lossless/test_gui" bench-lossless; fi; \
	    "$$dir/test_gui" bench-paired-auto; \
	    if test "$(PAIR)" = last; then "$$dir/lossless/test_gui" bench-lossless; fi ;; \
	  *) echo 'PAIR must be first or last' >&2; exit 1 ;; \
	esac

$(BUILD_DIR)/video-test/test_gui: $(TEST_DIR)/test_gui $(BUILD_DIR)/video-test/n2t-video
	cp $< $@

.PHONY: test-game-production
test-game-production: $(BUILD_DIR)/video-test/test_gui
	python3 tools/bench/test-production.py $<

.PHONY: test-video-fallback
test-video-fallback: $(TEST_DIR)/test_gui
	@set -e; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; cp $< "$$dir"; \
	$(CC) $(CFLAGS) $(WARNINGS) -Ilibn2t -Iprotocol video/main.c tests/video_fault.c \
		-Wl,--wrap=avcodec_send_frame -Wl,--wrap=avcodec_send_packet -o "$$dir/n2t-video" \
		$$($(PKG_CONFIG) --cflags --libs $(VIDEO_PKGS)); \
	env -u N2T_VIDEO_DECODER -u N2T_NVENC_RGB python3 tools/bench/test-production.py "$$dir/test_gui" fallback

test-gui-video: $(BUILD_DIR)/video-test/test_gui
	$< video

bench-gui-video: $(BUILD_DIR)/video-test/test_gui
	$< bench-video

$(BUILD_DIR)/video-test/check $(BUILD_DIR)/video-test/check-fallback test-video test-video-calibration: private override CFLAGS += -UNDEBUG
VIDEO_PLATFORM_SRCS := platform/posix/transport.c platform/posix/system.c \
	platform/$(PLATFORM_DIR)/exec.c platform/$(PLATFORM_DIR)/child_watch.c \
	$(if $(ANDROID_HOST),platform/$(PLATFORM_DIR)/android.c)
VIDEO_PLATFORM_HEADERS := platform/n2t_platform.h platform/platform_internal.h platform/linux/memfd_internal.h libn2t/n2t_tmp_internal.h
VIDEO_PLATFORM_LIBS := -pthread $(if $(ANDROID_HOST),-landroid-spawn)
$(BUILD_DIR)/video-test/check $(BUILD_DIR)/video-test/check-fallback: Makefile tests/video.c libn2t/n2t_video.c libn2t/n2t_video_internal.h libn2t/n2t_video.h protocol/n2t_proto.h $(VIDEO_PLATFORM_SRCS) $(VIDEO_PLATFORM_HEADERS)
$(BUILD_DIR)/video-test/check:
	mkdir -p $(@D)
	$(CC) $(CFLAGS) $(WARNINGS) -Ilibn2t -Iprotocol -Iplatform $(filter %.c,$^) $(VIDEO_PLATFORM_LIBS) -Wl,--wrap=waitpid -o $@

.PHONY: test-video-gop
test-video-gop: $(BUILD_DIR)/video-test/check $(BUILD_DIR)/video-test/n2t-video
	@set -e; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; \
	cp $^ "$$dir"; mkdir "$$dir/bench"; \
	$(call strict_video,SOFTWARE,SOFTWARE,$$dir/bench,-DN2T_BENCH_ON_DEMAND); \
	mv "$$dir/bench/n2t-video" "$$dir/experimental"; cd "$$dir"; \
	for mode in control on-demand; do \
		./check "$$mode" >stream.h264; \
		ffprobe -v error -show_entries frame=pict_type -of csv=p=0 stream.h264 >types; \
		awk -v mode="$$mode" '/^[IPB]/ { key = n == 0 || n == 301 || n == 303 || (mode == "control" && n % 60 == 0); \
			if (substr($$0,1,1) != (key ? "I" : "P")) exit 1; if (key) print mode, "IDR", n+0; n++ } \
			END { if (n != 305) exit 1 }' types; \
	done

$(BUILD_DIR)/video-test/check-fallback:
	mkdir -p $(@D)
	$(CC) $(CFLAGS) $(WARNINGS) -DN2T_VIDEO_NO_CLOSE_RANGE -Ilibn2t -Iprotocol -Iplatform $(filter %.c,$^) $(VIDEO_PLATFORM_LIBS) -Wl,--wrap=waitpid,--wrap=open -o $@

test-video: $(BUILD_DIR)/video-test/auto/n2t-video $(BUILD_DIR)/video-test/n2t-video $(TEST_DIR)/test_server $(BUILD_DIR)/video-test/check $(BUILD_DIR)/video-test/check-fallback
	$(CC) $(CFLAGS) $(WARNINGS) -Ilibn2t -Iprotocol tests/video_color.c -o $(BUILD_DIR)/video-test/color $$($(PKG_CONFIG) --cflags --libs $(VIDEO_PKGS))
	$(BUILD_DIR)/video-test/color
	@set -e; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; \
	cp $(BUILD_DIR)/video-test/check "$$dir"; \
	cp $< "$$dir"; (cd "$$dir" && ./check); \
	cp $(TEST_DIR)/test_server "$$dir"; \
	cp $(BUILD_DIR)/video-test/n2t-video "$$dir"; \
	(cd "$$dir" && ./test_server video && ./test_server partial && ./test_server feedback && ./test_server motion && ./test_server delayed && ./test_server invalid && ./test_server limited && \
		export N2T_VIDEO_OVERLAP=1 && ./test_server overlap && ./test_server overlap-fail && \
		./test_server overlap-timeout && ./check failures); \
	unlink "$$dir/n2t-video"; rm -f "$$dir/hang"; cp $(BUILD_DIR)/video-test/n2t-video "$$dir"; \
	cp --remove-destination $(BUILD_DIR)/video-test/check-fallback "$$dir/check"; \
	(cd "$$dir" && ./check failures); \
	unlink "$$dir/n2t-video"; cp "$$dir/check" "$$dir/n2t-video"; \
	(cd "$$dir" && ./test_server blur && ./test_server resize && ./test_server timeout)

.PHONY: bench-video-helper bench-video-pairs
$(BUILD_DIR)/video-profile/video-helper $(BUILD_DIR)/video-helper: Makefile tools/bench/video-helper.c gui/n2t_gui_video.h tools/bench/game-scene.h libn2t/n2t_video.c libn2t/n2t_video.h libn2t/n2t_video_internal.h protocol/n2t_proto.h $(VIDEO_PLATFORM_SRCS) $(VIDEO_PLATFORM_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(WARNINGS) -Ilibn2t -Iprotocol -Iplatform $(VIDEO_FLAGS) $(filter %.c,$^) $(VIDEO_PLATFORM_LIBS) -o $@ $$($(PKG_CONFIG) --cflags --libs sdl3) -lm
bench-video-helper: $(BUILD_DIR)/video-helper $(BUILD_DIR)/n2t-video
	$< $(VIDEO_ARGS)

.PHONY: bench-video-profile
bench-video-profile: $(BUILD_DIR)/video-profile/video-helper $(BUILD_DIR)/video-profile/n2t-video
	$< $(VIDEO_ARGS)

strict_video = $(CC) $(CFLAGS) $(4) $(WARNINGS) -Ilibn2t -Iprotocol -DN2T_VIDEO_TEST_ENCODER=$(1) -DN2T_VIDEO_TEST_DECODER=$(2) video/main.c -o "$(3)/n2t-video" $$($(PKG_CONFIG) --cflags --libs $(VIDEO_PKGS))
.PHONY: calibrate-video
calibrate-video: $(BUILD_DIR)/video-profile/video-helper $(BUILD_DIR)/video-profile/n2t-video
	@set -e; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; \
	mkdir "$$dir/auto"; cp $^ "$$dir/auto"; \
	for codec in NVIDIA VAAPI software; do \
		mkdir "$$dir/$$codec"; cp $< "$$dir/$$codec"; \
		case $$codec in VAAPI) dec=VA ;; software) dec=SOFTWARE ;; *) dec=NVIDIA ;; esac; \
		$(call strict_video,SOFTWARE,$$dec,$$dir/$$codec,-DN2T_VIDEO_PROFILE); \
	done; \
	capture="$$CAPTURE"; \
	if test -z "$$capture"; then capture="$$dir/pan"; "$$dir/auto/video-helper" encode "$$capture"; fi; \
	python3 tools/bench/calibrate-video.py "$$dir" "$$capture"

.PHONY: test-video-profile test-video-calibration
test-video-calibration: $(BUILD_DIR)/video-profile/video-helper $(BUILD_DIR)/video-profile/n2t-video
	python3 tools/bench/test-calibrate-video.py
	@set -e; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; cp $< "$$dir"; \
	$(call strict_video,SOFTWARE,SOFTWARE,$$dir,-DN2T_VIDEO_PROFILE); \
	"$$dir/video-helper" encode "$$dir/pan"; \
	cp --remove-destination $(BUILD_DIR)/video-profile/n2t-video "$$dir"; \
	N2T_VIDEO_DECODER=software "$$dir/video-helper" decode "$$dir/pan" >"$$dir/log"; \
	grep '^decode ms .* jobs NVIDIA 0 VAAPI 0 software 120$$' "$$dir/log"; \
	$(CC) $(CFLAGS) $(WARNINGS) -DN2T_VIDEO_PROFILE -Ilibn2t -Iprotocol video/main.c tests/video_no_gpu.c \
		-Wl,--wrap=av_hwdevice_ctx_create -Wl,--wrap=avcodec_open2 -o "$$dir/n2t-video" \
		$$($(PKG_CONFIG) --cflags --libs $(VIDEO_PKGS)); \
	SDL_VIDEO_DRIVER=offscreen SDL_RENDER_DRIVER=software N2T_VIDEO_DECODER=vaapi "$$dir/video-helper" render "$$dir/pan" >"$$dir/log"; \
	grep '^renderer=software formats=0 output=RGBA$$' "$$dir/log"; \
	grep '^decode RGBA conversion ms ' "$$dir/log"; \
	grep '^pipeline ms .* jobs NVIDIA 0 VAAPI 0 software 120$$' "$$dir/log"; \
	SDL_VIDEO_DRIVER=offscreen SDL_RENDER_DRIVER=opengl LIBGL_ALWAYS_SOFTWARE=1 MESA_SHADER_CACHE_DISABLE=true \
		N2T_VIDEO_DECODER=vaapi "$$dir/video-helper" render "$$dir/pan" >"$$dir/log"; \
	grep '^renderer=opengl formats=[23] output=IYUV$$' "$$dir/log"; \
	grep '^decode YUV packing ms ' "$$dir/log"; \
	grep '^pipeline ms .* jobs NVIDIA 0 VAAPI 0 software 120$$' "$$dir/log"

test-video-profile: $(BUILD_DIR)/video-profile/video-helper $(BUILD_DIR)/video-test/n2t-video
	@set -e; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; cp $^ "$$dir"; \
	if "$$dir/video-helper" >"$$dir/log" 2>&1; then exit 1; fi; \
	grep -q 'missing or stale decode profile' "$$dir/log"; \
	if "$$dir/video-helper" encode "$$dir/pan" >"$$dir/log" 2>&1; then exit 1; fi; \
	grep -q 'missing or stale encode profile' "$$dir/log"; \
	$(call strict_video,SOFTWARE,SOFTWARE,$$dir,-DN2T_VIDEO_PROFILE); \
	N2T_NVENC_RGB=1 "$$dir/video-helper" >"$$dir/log"; cat "$$dir/log"; \
	grep -qx 'encode input rgba 0 planar 120' "$$dir/log"; \
	grep -q '^encode helper CPU ms p50 ' "$$dir/log"; \
	grep -qx 'decode GPU download incl sync ms p50 0.000000 p95 0.000000' "$$dir/log"; \
	test "$$(grep -c '^decode .* ms p50 .* p95 ' "$$dir/log")" = 7

.PHONY: bench-gui-video-pairs
bench-gui-video-pairs: $(TEST_DIR)/test_gui
	@set -e; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; status=0; cp $< "$$dir"; \
	for enc in NVIDIA VA SOFTWARE; do for dec in NVIDIA VA SOFTWARE; do \
		echo "$$enc -> $$dec"; \
		$(call strict_video,$$enc,$$dec,$$dir); \
		"$$dir/test_gui" matched-auto || status=1; \
	done; done; exit $$status

# Each capture is decoded by every backend. Strict helpers cannot silently fall back.
bench-video-pairs: $(BUILD_DIR)/video-profile/video-helper
	@set -e; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; status=0; \
	for codec in NVIDIA VA SOFTWARE; do \
		mkdir "$$dir/$$codec"; cp $< "$$dir/$$codec"; \
		$(call strict_video,$$codec,$$codec,$$dir/$$codec,-DN2T_VIDEO_PROFILE); \
	done; \
	for enc in NVIDIA VA SOFTWARE; do \
		echo "encode $$enc"; \
		"$$dir/$$enc/video-helper" encode "$$dir/pan-$$enc" || { status=1; continue; }; \
		for dec in NVIDIA VA SOFTWARE; do \
			echo "$$enc -> $$dec"; \
			"$$dir/$$dec/video-helper" decode "$$dir/pan-$$enc" || status=1; \
		done; \
	done; exit $$status
endif

# The suite runs the nested video check separately so its failure cannot skip the CLI.
RESOLVED_TESTS := $(sort $(TESTS) $(TEST_AUX) $(CLI_VIDEO_TEST))
.PHONY: print-ci-tests print-ci-programs check-ci-features
print-ci-tests:
	@printf '%s\n' $(RESOLVED_TESTS)

print-ci-programs:
	@printf '%s\n' $(sort $(PROGRAMS))

ci_require = $(if $(filter 1,$($(1))),$(if $(2),,$(error $(1)=1 requires $(3))))
CI_MISSING := $(filter-out $(RESOLVED_TESTS),$(CI_EXPECT_TESTS))
CI_MISSING += $(filter-out $(RESOLVED_TESTS) $(CI_STANDALONE_TESTS),$(CI_REQUIRE_TESTS))
ifneq ($(origin CI_EXPECT_TESTS),undefined)
CI_EXTRA := $(filter-out $(CI_EXPECT_TESTS),$(RESOLVED_TESTS))
endif

check-ci-features: check-deps $(if $(N2T_SERVER_ONLY),,check-jsoncpp)
	$(call ci_require,REQUIRE_KEYMAP,$(HAVE_KEYMAP),xkbcommon)
	$(call ci_require,REQUIRE_X11,$(HAVE_X11),Linux with $(X11_PKGS) and Xvfb)
	$(call ci_require,REQUIRE_WL,$(HAVE_WL_TEST),Linux with $(WL_PKGS) and wayland-client)
	$(call ci_require,REQUIRE_GUI_WAYLAND_SCROLL,$(HAVE_GUI_WAYLAND_SCROLL),wayland-client >= 1.22)
	$(call ci_require,REQUIRE_WL_DMABUF,$(HAVE_WL_DMABUF),Wayland with $(WL_DMABUF_PKGS) and linux-dmabuf-v1.xml)
	$(call ci_require,REQUIRE_FONTCONFIG,$(FONTCONFIG_LIBS),fontconfig)
	$(call ci_require,REQUIRE_CEF,$(HAVE_CEF),CEF headers in $(CEF_INCLUDE) and libcef.so in $(CEF_LIB))
	$(call ci_require,REQUIRE_X11,$(filter $(BUILD_DIR)/n2t-x11,$(PROGRAMS)),$(BUILD_DIR)/n2t-x11)
	$(call ci_require,REQUIRE_WL,$(filter $(BUILD_DIR)/n2t-wl,$(PROGRAMS)),$(BUILD_DIR)/n2t-wl)
	$(call ci_require,REQUIRE_CEF,$(filter $(BUILD_DIR)/n2t-web,$(PROGRAMS)),$(BUILD_DIR)/n2t-web)
	$(call ci_require,REQUIRE_VIDEO,$(HAVE_VIDEO),Linux with $(VIDEO_PKGS))
	$(if $(CI_MISSING),$(error Missing tests: $(CI_MISSING)))
	$(if $(CI_EXTRA),$(error Unexpected tests: $(CI_EXTRA)))
ifneq ($(filter 1,$(REQUIRE_WL) $(REQUIRE_WL_DMABUF)),)
	@command -v wayland-scanner >/dev/null || { echo "Missing wayland-scanner" >&2; exit 1; }
endif
ifeq ($(REQUIRE_VIDEO),1)
	@$(PKG_CONFIG) --print-errors --exists sdl3 sdl3-ttf
	@for t in ffmpeg ffprobe python3; do \
		command -v $$t >/dev/null || { echo "Missing video tool: $$t" >&2; exit 1; }; \
	done
	@ffmpeg -hide_banner -encoders | grep -q '^ V[^ ]* libx264 ' || { echo "Missing libx264 encoder" >&2; exit 1; }
	@ffmpeg -hide_banner -decoders | grep -q '^ V[^ ]* h264 ' || { echo "Missing H.264 decoder" >&2; exit 1; }
endif

# Give each toolchain its own objects, tests and relative Ghostty runtime path.
check-ci: check-ci-features $(VT_LIB)
	@$(if $(dry_run),exit 0;) set -e; mkdir -p "$(BUILD_DIR)"; \
	root=$$(mktemp -d "$(BUILD_DIR)/check-ci.XXXXXXXX"); trap 'rm -rf "$$root"' EXIT; \
	status=0; \
	for cc in gcc clang; do \
		flags='-O2 -g -Werror'; \
		if [ "$$cc" = gcc ]; then \
			cxx=g++; flags="$$flags -D_FORTIFY_SOURCE=3"; \
		else \
			cxx=clang++; \
			if ! command -v clang >/dev/null || ! command -v clang++ >/dev/null; then \
				echo "Skipping Clang (clang and clang++ required)"; continue; \
			fi; \
		fi; \
		dir="$$root/$$cc"; mkdir "$$dir"; ln -s "$(abspath $(GHOSTTY))" "$$dir/ghostty-vt"; \
		echo "Testing with $$cc and $$cxx"; \
		$(MAKE) test CC="$$cc" CXX="$$cxx" CFLAGS="$$flags" CXXFLAGS="$$flags" \
			BUILD_DIR="$$dir" TEST_DIR="$$dir/tests/bin" || status=1; \
	done; \
	tools/check-platform-ifdefs.sh || status=1; \
	exit $$status
