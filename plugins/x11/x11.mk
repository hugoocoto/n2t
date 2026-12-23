ifndef X11_PKGS
X11_PKGS := x11 xdamage xtst xrandr xext xkbcommon
ifneq ($(shell $(PKG_CONFIG) --exists $(X11_PKGS) && which Xvfb 2>/dev/null),)
$(OBJ_DIR)/plugins/x11/main.o $(OBJ_DIR)/tests/test_x11_input.o: private DEP_CFLAGS += $(shell $(PKG_CONFIG) --cflags $(X11_PKGS))
$(BUILD_DIR)/n2t-x11: $(call objects,plugins/x11/main.c)
$(BUILD_DIR)/n2t-x11 $(TEST_DIR)/test_x11_input: private DEP_LIBS += $(shell $(PKG_CONFIG) --libs $(X11_PKGS))
PROGRAMS += $(BUILD_DIR)/n2t-x11

$(OBJ_DIR)/tests/test_x11.o: private DEP_CFLAGS += -DBIN_DIR='"$(BUILD_DIR)"' $(shell $(PKG_CONFIG) --cflags x11)
$(TEST_DIR)/test_x11: private DEP_LIBS += $(shell $(PKG_CONFIG) --libs x11)
$(BUILD_DIR)/probe-x11.so: private DEP_CFLAGS += -DPROBE_X11 $(shell $(PKG_CONFIG) --cflags $(X11_PKGS))
$(TEST_DIR)/test_x11: | $(BUILD_DIR)/probe-x11.so $(BUILD_DIR)/n2t-x11 $(BUILD_DIR)/n2t-server

# With -f Makefile -f plugins/x11/x11.mk the program link rule has already expanded.
ifdef CORE_PROGRAMS
$(BUILD_DIR)/n2t-x11: $(N2T_LIB)
	$(CC) $(CFLAGS) $(LDFLAGS) $(filter %.o,$^) $(N2T_LIB) -o $@ $(LDLIBS) $(DEP_LIBS) $(N2T_LIB_LIBS) $(LUA_LIBS) -lm
endif
else
PLUGIN_MANIFESTS := $(filter-out plugins/x11/%,$(PLUGIN_MANIFESTS))
TESTS := $(filter-out $(TEST_DIR)/test_x11 $(TEST_DIR)/test_x11_input,$(TESTS))
endif
endif
