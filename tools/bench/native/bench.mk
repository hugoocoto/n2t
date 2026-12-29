# Include after the main build rules. All native tools share a multicall executable.
bench_src := tools/bench/native
bench_bin := $(BUILD_DIR)/bench
bench_tests := $(TEST_DIR)/bench
bench_obj := $(BUILD_DIR)/obj/$(bench_src)
bench_objs := $(addprefix $(bench_obj)/,main.o child.o pathbench.o fanout.o replay.o sdkbench.o codec.o p72.o)
bench_programs := $(addprefix $(bench_bin)/,pathbench fanout zstd_replay sdkbench codec_compare run)
bench_pkgs := jsoncpp libcrypto libzstd liblz4 zlib
BENCH_GHOSTTY ?= $(if $(wildcard $(GHOSTTY)/include/ghostty/vt.h),$(GHOSTTY),$(abspath build/ghostty-vt))
.PHONY: benchmarks smoke-bridge test-bench-native
benchmarks: $(bench_programs) $(bench_bin)/terminal
$(bench_obj)/%.o: $(bench_src)/%.cpp $(bench_src)/bench.mk $(CONFIG)
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CFLAGS) $(CXXFLAGS) -std=c++17 $(WARNINGS) -pthread -Iprotocol \
	  -DBENCH_ROOT='"$(CURDIR)"' $$($(PKG_CONFIG) --cflags $(bench_pkgs)) -MMD -MP -c $< -o $@
-include $(bench_objs:.o=.d)
$(bench_bin)/native: $(bench_objs) $(N2T_LIB)
	@mkdir -p $(@D)
	$(CXX) $(CFLAGS) $(CXXFLAGS) $(LDFLAGS) $^ $$($(PKG_CONFIG) --libs $(bench_pkgs)) -pthread $(LDLIBS) -o $@
$(bench_bin)/terminal: $(bench_src)/terminal.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -std=gnu11 $< $(LDFLAGS) -o $@
$(bench_programs) $(bench_tests)/smoke_bridge $(bench_tests)/test_bench: $(bench_bin)/native
	@mkdir -p $(@D)
	ln -sf "$(abspath $<)" "$@"
$(bench_bin)/run $(bench_tests)/test_bench: | $(bench_bin)/terminal
test-bench-native: $(bench_tests)/test_bench $(bench_programs)
	BENCH_GHOSTTY="$(BENCH_GHOSTTY)" $(bench_tests)/test_bench
smoke-bridge: $(bench_tests)/smoke_bridge $(BUILD_DIR)/n2t-server $(BUILD_DIR)/n2t
	$(bench_tests)/smoke_bridge "$(BUILD_DIR)"

$(OBJ_DIR)/tools/bench/peer.o: private DEP_CFLAGS += -Igui $(shell $(PKG_CONFIG) --cflags sdl3 sdl3-ttf)
-include $(OBJ_DIR)/tools/bench/peer.d
$(BUILD_DIR)/peer: $(OBJ_DIR)/tools/bench/peer.o $(OBJ_DIR)/gui/n2t_gui_render.o $(N2T_LIB)
	$(CC) $(CFLAGS) $(LDFLAGS) $(filter %.o,$^) $(N2T_LIB) $(SDL_LIBS) $(N2T_LIB_LIBS) $(LDLIBS) -lm -o $@

# Optional X11 probe, separate from the headless multicall tools.
.PHONY: bench-visible
bench-visible: $(bench_bin)/visible $(addprefix $(BUILD_DIR)/n2t-,server term gui) $(BUILD_DIR)/n2t
$(bench_bin)/visible: $(bench_src)/visible.cpp $(bench_src)/common.hpp $(bench_src)/bench.mk $(CONFIG)
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CFLAGS) $(CXXFLAGS) -std=c++17 $(WARNINGS) -DBENCH_ROOT='"$(CURDIR)"' \
	  -DBENCH_CEF_DIR='"$(CEF_LIB)"' $< $(LDFLAGS) $$($(PKG_CONFIG) --cflags --libs jsoncpp x11 xtst) $(LDLIBS) -o $@

# Observe frames before SDK expansion only in this probe.
.PHONY: bench-echo
bench-echo: $(bench_bin)/echo-zstd $(bench_bin)/terminal $(addprefix $(BUILD_DIR)/n2t-,server term)
$(bench_obj)/echo.o: private CPPFLAGS += -Ilibn2t $(N2T_LIB_CFLAGS)
-include $(bench_obj)/echo.d
$(bench_bin)/echo-zstd: $(bench_obj)/echo.o $(bench_obj)/child.o $(N2T_LIB)
	@mkdir -p $(@D)
	$(CXX) $(CFLAGS) $(CXXFLAGS) $(LDFLAGS) $^ -Wl,--wrap=n2t_frame_reader_pop \
	  $$($(PKG_CONFIG) --libs jsoncpp libcrypto) $(N2T_LIB_LIBS) $(LDLIBS) -o $@

# Replay complete DRAW lists from the terminal and picker without a server.
.PHONY: bench-prefix
bench-prefix: $(bench_bin)/prefix_replay
$(bench_obj)/prefix.o: private CPPFLAGS += -Ilibn2t -Iplugins/picker
-include $(bench_obj)/prefix.d $(bench_obj)/prefix_vt.d
$(bench_bin)/prefix_replay: $(bench_obj)/prefix.o $(bench_obj)/prefix_vt.o $(OBJ_DIR)/plugins/term/vt_backend.o $(OBJ_DIR)/plugins/term/vt_images.o \
                           $(OBJ_DIR)/plugins/picker/picker_core.o $(N2T_LIB)
	@mkdir -p $(@D)
	$(CXX) $(CFLAGS) $(CXXFLAGS) $(LDFLAGS) $^ $(VT_LIBS) $(N2T_LIB_LIBS) \
	  $$($(PKG_CONFIG) --libs $(bench_pkgs)) $(LDLIBS) -o $@

# Offline raster replay using the PDF plugin's renderer.
.PHONY: bench-scroll
bench-scroll: $(bench_bin)/scroll_replay
$(bench_obj)/scroll.o: private CPPFLAGS += -Ilibn2t -Iplugins/pdf $(shell $(PKG_CONFIG) --cflags $(PDF_PKGS))
-include $(bench_obj)/scroll.d
$(bench_bin)/scroll_replay: $(bench_obj)/scroll.o $(OBJ_DIR)/plugins/pdf/pdf_core.o $(N2T_LIB)
	@mkdir -p $(@D)
	$(CXX) $(CFLAGS) $(CXXFLAGS) $(LDFLAGS) $^ $(N2T_LIB_LIBS) \
	  $$($(PKG_CONFIG) --libs $(bench_pkgs) $(PDF_PKGS)) $(LDLIBS) -o $@

# Optional offscreen EGL experiment, outside the portable build.
.PHONY: bench-gpu
bench-gpu: $(bench_bin)/gpu
$(bench_bin)/gpu: $(bench_src)/gpu.cpp $(bench_src)/common.hpp $(bench_src)/bench.mk $(N2T_LIB)
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CFLAGS) $(CXXFLAGS) -std=c++17 $(WARNINGS) -DBENCH_ROOT='"$(CURDIR)"' \
	  -Ilibn2t $< $(LDFLAGS) $(N2T_LIB) $(N2T_LIB_LIBS) $$($(PKG_CONFIG) --cflags --libs jsoncpp sdl3 egl glesv2) $(LDLIBS) -o $@

# Optional media probe with an active writer for the private game fixture.
$(BUILD_DIR)/game-video: tools/bench/game-video.c tools/bench/game-source.c tools/bench/game-source.h \
                         tools/bench/game-scene.h $(bench_src)/bench.mk $(CORE_LIB)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -std=gnu11 -DN2T_VIDEO_SOURCE -Iprotocol -Ilibn2t \
	  $(N2T_LIB_CFLAGS) $(filter %.c,$^) $(LDFLAGS) $(CORE_LIB) $(N2T_LIB_LIBS) \
	  $$($(PKG_CONFIG) --cflags --libs sdl3 libavcodec libavutil libswscale) $(LDLIBS) -lm -o $@
