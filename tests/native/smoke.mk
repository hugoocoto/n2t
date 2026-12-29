# Included after the main build rules. Keep the runner out of the unit test loop.
smoke_runner := $(TEST_DIR)/native/smoke
smoke_packages := jsoncpp x11 xtst sdl3
smoke_objects := $(patsubst tests/native/%.cpp,$(BUILD_DIR)/obj/tests/native/%.o,\
    $(addprefix tests/native/,smoke.cpp display.cpp cli.cpp ssh_cli.cpp terminal.cpp readonly.cpp multiview.cpp picker.cpp tabs.cpp))

$(smoke_objects): $(BUILD_DIR)/obj/tests/native/%.o: tests/native/%.cpp tests/native/smoke.mk $(CONFIG)
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CFLAGS) $(CXXFLAGS) -std=c++17 $(WARNINGS) -Iprotocol -Ilibn2t \
	    $(shell $(PKG_CONFIG) --cflags $(smoke_packages)) -MMD -MP -c $< -o $@

-include $(smoke_objects:.o=.d)

$(smoke_runner): $(smoke_objects) $(BUILD_DIR)/libn2t.a
	@mkdir -p $(@D)
	$(CXX) $(CFLAGS) $(CXXFLAGS) $(LDFLAGS) $^ -o $@ $(shell $(PKG_CONFIG) --libs $(smoke_packages)) $(N2T_LIB_LIBS) $(LDLIBS)

.PHONY: smoke-hyprland
smoke-hyprland: $(BUILD_DIR)/n2t $(addprefix $(BUILD_DIR)/n2t-,gui server term)
	bash tests/test_hyprland_headless.sh "$(BUILD_DIR)"

ifeq ($(SYSTEM),Linux)
smoke_loss := smoke-ssh-loss
.PHONY: smoke-network-loss
smoke-network-loss: $(BUILD_DIR)/bench/zstd_replay $(BUILD_DIR)/n2t-server
	bash tests/native/network_loss.sh "$(BUILD_DIR)"
endif

smoke_headless := smoke-cli smoke-continue
smoke_desktop := smoke-picker smoke-tabs smoke-tabs-wayland smoke-ssh-cli $(smoke_loss) smoke-readonly smoke-multiview smoke-terminal smoke-terminal-wayland
.PHONY: $(smoke_headless) $(smoke_desktop)
$(smoke_headless) $(smoke_desktop): $(smoke_runner) $(addprefix $(BUILD_DIR)/n2t-,server term)
$(smoke_headless) smoke-picker smoke-tabs smoke-tabs-wayland smoke-ssh-cli $(smoke_loss) smoke-multiview: $(BUILD_DIR)/n2t $(BUILD_DIR)/n2t_config.lua
smoke-picker: $(addprefix $(BUILD_DIR)/n2t-,board image)
smoke-tabs smoke-tabs-wayland: $(addprefix $(BUILD_DIR)/n2t-,files nvim)
smoke-ssh-cli: $(BUILD_DIR)/n2t-files
ifeq ($(SYSTEM),Linux)
# Host root is unmapped. Use subordinate IDs for a private root, keeping sshd unprivileged.
smoke-ssh-loss: private smoke_prefix = unshare --mount --map-auto --map-current-user --keep-caps \
    setpriv --reuid=0 --regid=0 --clear-groups sh -ec '\
        mount -t tmpfs -o mode=0755 tmpfs /mnt; \
        for dir in /usr /bin /sbin /lib /lib64 /etc /dev /proc /sys /run /tmp \
                "$(abspath $(BUILD_DIR))" "$(abspath $(TEST_DIR))" "$(realpath $(GHOSTTY))"; do \
            test -d "$$dir" || continue; \
            mkdir -p "/mnt$$dir"; mount --rbind "$$dir" "/mnt$$dir"; \
        done; \
        exec chroot /mnt setpriv --reuid=$(shell id -u) --regid=$(shell id -g) --clear-groups \
            --inh-caps=+sys_admin,+net_admin --ambient-caps=+sys_admin,+net_admin "$$@"' sh
endif

$(smoke_headless):
	"$(smoke_runner)" "$@" "$(BUILD_DIR)"

# Avoid -d (--auto-display / Xvfb -displayfd), which probes starting at :0 and can unlink
# a live Xwayland /tmp/.X11-unix/X0 socket. Start at :100 with -a instead.
smoke_display := -a -n 100
# Concurrent xvfb-run processes can choose the same free display before Xvfb starts.
smoke-tabs: private smoke_display := -n 110 -a
smoke-picker: private smoke_display := -n 120 -a
smoke-ssh-cli: private smoke_display := -n 130 -a
smoke-terminal smoke-terminal-wayland: private smoke_screen := 1024x768
$(smoke_desktop): $(BUILD_DIR)/n2t-gui
	xvfb-run $(smoke_display) -s "-screen 0 $(or $(smoke_screen),1280x800)x24" \
	    sh -c 'N2T_TEST_DISPLAY="$$DISPLAY" exec "$$@"' sh $(smoke_prefix) "$(abspath $(smoke_runner))" "$@" "$(abspath $(BUILD_DIR))"
