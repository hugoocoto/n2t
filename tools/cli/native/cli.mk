CLI_SRC := tools/cli/native
CLI_OBJ := $(OBJ_DIR)/$(CLI_SRC)
CLI_COMMON := $(addprefix $(CLI_OBJ)/,support.o catalog.o descriptor.o manager.o connect.o command.o capabilities.o tabs.o picker.o)
CLI_CFLAGS := $(shell $(PKG_CONFIG) --cflags jsoncpp)
CLI_CFLAGS += -DN2T_BUILD_DIR='"$(subst ','"'"',$(abspath $(BUILD_DIR)))"'
CLI_LIBS := $(shell $(PKG_CONFIG) --libs jsoncpp)
CONFIG_VARS += CXX CXXFLAGS CLI_CFLAGS CLI_LIBS

.PHONY: check-jsoncpp
check-jsoncpp:
	@$(PKG_CONFIG) --print-errors --exists jsoncpp

$(CLI_OBJ)/%.o: $(CLI_SRC)/%.cpp $(CLI_SRC)/cli.mk $(CONFIG) | check-jsoncpp
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(INCLUDES) $(CLI_CFLAGS) $(N2T_LIB_CFLAGS) $(WARNINGS) $(CFLAGS) $(CXXFLAGS) -std=c++17 -MMD -MP -c $< -o $@

$(CLI_OBJ)/main.o $(CLI_OBJ)/test_cli.o: private CLI_CFLAGS += -I$(CLI_OBJ)
$(CLI_OBJ)/catalog.o: private CLI_CFLAGS += -I$(CLI_OBJ) -I$(GHOSTTY)/include -Ithirdparty/ghostty/include
$(CLI_OBJ)/main.o $(CLI_OBJ)/test_cli.o $(CLI_OBJ)/catalog.o: $(CLI_OBJ)/version.h
$(CLI_OBJ)/version.h: .release-please-manifest.json FORCE
	@mkdir -p $(@D)
	@version=$$(awk -F'"' '$$2 == "." {print $$4}' $<); test -n "$$version" || exit 1; \
	rev=$$(test -e .git && git describe --always --dirty --exclude '*' 2>/dev/null || true); \
	printf '#define N2T_CLI_VERSION "%s"\n' "$$version$${rev:+ ($$rev)}" > $@.tmp
	@if cmp -s $@.tmp $@; then $(RM) $@.tmp; else mv $@.tmp $@; fi

-include $(CLI_COMMON:.o=.d) $(CLI_OBJ)/destination.d $(CLI_OBJ)/main.d $(CLI_OBJ)/test_cli.d $(CLI_OBJ)/test_popout.d

$(BUILD_DIR)/n2t_config.lua: tools/cli/n2t_config.lua
	@mkdir -p $(@D)
	install -m 644 $< $@

$(BUILD_DIR)/n2t: $(CLI_OBJ)/main.o $(CLI_OBJ)/destination.o $(OBJ_DIR)/tools/n2t_bridge.o $(SERVER_CORE) | $(BUILD_DIR)/n2t_config.lua
$(CLI_OBJ)/test_cli.o: private CLI_CFLAGS += -DN2T_SOURCE_DIR=\"$(CURDIR)\"
$(TEST_DIR)/test_cli_native: $(CLI_OBJ)/test_cli.o
$(TEST_DIR)/test_popout: $(CLI_OBJ)/test_popout.o $(SERVER_CORE)
$(BUILD_DIR)/n2t $(TEST_DIR)/test_cli_native: $(CLI_OBJ)/tabs.o
$(BUILD_DIR)/n2t $(TEST_DIR)/test_cli_native $(TEST_DIR)/test_popout: $(filter-out $(CLI_OBJ)/tabs.o,$(CLI_COMMON)) $(CORE_LIB)
	@mkdir -p $(@D)
	$(CXX) $(CFLAGS) $(CXXFLAGS) $(LDFLAGS) $(filter %.o,$^) $(CORE_LIB) -o $@ $(LDLIBS) $(CLI_LIBS) $(LUA_LIBS) $(N2T_LIB_LIBS) -lm

.PHONY: test-cli-native
test-cli-native: $(TEST_DIR)/test_cli_native $(TEST_DIR)/test_popout $(BUILD_DIR)/n2t $(addprefix $(BUILD_DIR)/n2t-,server board term)
	$(TEST_DIR)/test_popout
	@$(test_setup); \
	$(TEST_DIR)/test_cli_native "$(abspath $(BUILD_DIR))" "$(VT_LIB)"

# Keep native CLI title handling outside the shared SDL and browser callbacks.
$(OBJ_DIR)/gui/main.o: private DEP_CFLAGS += -DSDL_MAIN_HANDLED -DSDL_AppIterate=n2t_gui_iterate
$(OBJ_DIR)/gui/main.o: $(CLI_SRC)/cli.mk
$(CLI_OBJ)/desktop_title.o: private DEP_CFLAGS += $(shell $(PKG_CONFIG) --cflags sdl3)
$(BUILD_DIR)/n2t-gui: $(CLI_OBJ)/desktop_title.o
-include $(CLI_OBJ)/desktop_title.d
