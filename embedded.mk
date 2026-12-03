# Independent C++ checker; intentionally excludes hardware simulation frontends.
EMBEDDED_BUILD ?= $(abspath build/embedded)
EMBEDDED_SRC := $(abspath src/test/csrc/difftest/embedded)
EMBEDDED_GENERATED := $(EMBEDDED_BUILD)/profile-root/build/generated-src
CXX ?= g++
EMBEDDED_MILL_VERSION ?= 0.12.17
SOURCES := src/test/csrc/difftest/difftest.cpp src/test/csrc/difftest/refproxy.cpp \
 src/test/csrc/difftest/diffstate.cpp src/test/csrc/difftest/difftrace.cpp \
 src/test/csrc/difftest/checkers/instructions.cpp src/test/csrc/difftest/checkers/traps.cpp \
 src/test/csrc/difftest/checkers/sync_states.cpp src/test/csrc/common/stopwatch.cpp \
 src/test/csrc/difftest/embedded/runtime.cpp
OBJECTS := $(addprefix $(EMBEDDED_BUILD)/obj/,$(SOURCES:.cpp=.o))
CPPFLAGS += -DCONFIG_DIFFTEST_EMBEDDED -DREF_PROXY=NemuProxy -I$(EMBEDDED_GENERATED) -Iconfig \
 -Isrc/test/csrc/common -Isrc/test/csrc/difftest -Isrc/test/csrc/plugin/spikedasm \
 -Isrc/test/csrc/plugin/include -Isrc/test/csrc/plugin/matrix
CXXFLAGS += -std=c++17 -O2 -g -fPIC -fvisibility=hidden -Wall -Wextra \
 -Wno-unused-parameter -Wno-sign-compare -Wno-unused-variable -Wno-reorder

.DEFAULT_GOAL := embedded
.PHONY: embedded embedded-test
embedded: $(EMBEDDED_BUILD)/librtl_difftest_embed.so

$(EMBEDDED_GENERATED)/difftest-state.h: $(EMBEDDED_SRC)/profile.json $(EMBEDDED_SRC)/generator.build.mill src/test/scala/EmbeddedHeaderMain.scala src/main/scala/Difftest.scala src/main/scala/Bundles.scala src/main/scala/Gateway.scala
	@mkdir -p $(EMBEDDED_BUILD)/profile-root
	cp $(EMBEDDED_SRC)/generator.build.mill $(EMBEDDED_BUILD)/profile-root/build.mill
	cd $(EMBEDDED_BUILD)/profile-root && RTL_DIFFTEST_SOURCE_ROOT=$(CURDIR) NOOP_HOME=$(EMBEDDED_BUILD)/profile-root MILL_VERSION=$(EMBEDDED_MILL_VERSION) mill -i generator.runMain difftest.EmbeddedHeaderMain $(EMBEDDED_SRC)/profile.json

$(EMBEDDED_BUILD)/obj/%.o: %.cpp $(EMBEDDED_GENERATED)/difftest-state.h
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(EMBEDDED_BUILD)/librtl_difftest_embed.so: $(OBJECTS) $(EMBEDDED_SRC)/exports.map
	$(CXX) -shared -Wl,-z,defs -Wl,--version-script=$(EMBEDDED_SRC)/exports.map -o $@ $(OBJECTS) -ldl

embedded-test: embedded
	RTL_DIFFTEST_LIBRARY=$(EMBEDDED_BUILD)/librtl_difftest_embed.so python3 $(EMBEDDED_SRC)/tests/test_runtime.py

-include $(OBJECTS:.o=.d)
