# Generate the RV64GCV bundle declarations in a private Mill project.
EMBEDDED_BUILD ?= $(abspath build/embedded)
EMBEDDED_SRC := $(abspath src/test/csrc/difftest/embedded)
PROFILE_ROOT := $(EMBEDDED_BUILD)/profile-root
GENERATED := $(PROFILE_ROOT)/build/generated-src
SCALA_SOURCES := $(shell find src/main/scala -name '*.scala') src/test/scala/EmbeddedHeaderMain.scala

SOURCES := src/test/csrc/difftest/difftest.cpp \
           src/test/csrc/difftest/refproxy.cpp \
           src/test/csrc/difftest/diffstate.cpp \
           src/test/csrc/difftest/difftrace.cpp \
           src/test/csrc/difftest/checkers/instructions.cpp \
           src/test/csrc/difftest/checkers/store.cpp \
           src/test/csrc/difftest/checkers/globalmem.cpp \
           src/test/csrc/difftest/goldenmem.cpp \
           config/config.cpp \
           src/test/csrc/difftest/checkers/traps.cpp \
           src/test/csrc/difftest/checkers/sync_states.cpp \
           src/test/csrc/common/stopwatch.cpp \
           src/test/csrc/difftest/embedded/runtime.cpp
OBJECTS := $(addprefix $(EMBEDDED_BUILD)/obj/,$(SOURCES:.cpp=.o))
CPPFLAGS += -DCONFIG_DIFFTEST_EMBEDDED -DREF_PROXY=NemuProxy -I$(GENERATED) -Iconfig \
            -Isrc/test/csrc/common -Isrc/test/csrc/difftest -Isrc/test/csrc/plugin/spikedasm \
            -Isrc/test/csrc/plugin/include -Isrc/test/csrc/plugin/matrix
CXXFLAGS += -std=c++17 -O2 -g -fPIC -fvisibility=hidden -Wall -Wextra \
            -Wno-unused-parameter -Wno-sign-compare -Wno-unused-variable -Wno-reorder

$(EMBEDDED_BUILD)/librtl_difftest_embed.so: $(OBJECTS) $(EMBEDDED_SRC)/exports.map
	$(CXX) -shared -Wl,-z,defs -Wl,--version-script=$(EMBEDDED_SRC)/exports.map -o $@ $(OBJECTS) -ldl

$(GENERATED)/difftest-state.h: $(EMBEDDED_SRC)/profile.json $(EMBEDDED_SRC)/generator.build.mill \
                               $(SCALA_SOURCES) .mill-version
	@mkdir -p $(PROFILE_ROOT)
	cp $(EMBEDDED_SRC)/generator.build.mill $(PROFILE_ROOT)/build.mill
	cp .mill-version $(PROFILE_ROOT)/
	cd $(PROFILE_ROOT) && RTL_DIFFTEST_SOURCE_ROOT=$(CURDIR) NOOP_HOME=$(PROFILE_ROOT) \
	    mill -i generator.runMain difftest.EmbeddedHeaderMain $(EMBEDDED_SRC)/profile.json

$(EMBEDDED_BUILD)/obj/%.o: %.cpp $(GENERATED)/difftest-state.h embedded.mk
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

-include $(OBJECTS:.o=.d)
