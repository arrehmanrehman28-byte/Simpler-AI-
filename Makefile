CXX      ?= g++
PREFIX   ?= /usr/local
CXXFLAGS ?= -O2 -Wall -Wextra -Wpedantic
CPPFLAGS  = -std=c++17 -Iinclude -MMD -MP
PYTHON   ?= python3

ifeq ($(OS),Windows_NT)
  EXE      := .exe
  LDFLAGS  ?= -static -pthread -lws2_32 -lpsapi -lshell32 -luser32
else
  EXE      :=
  LDFLAGS  ?= -pthread
  UNAME_S  := $(shell uname -s)
  ifeq ($(UNAME_S),Darwin)
    CXXFLAGS += -Wno-deprecated-declarations
  endif
endif

TARGET    := simpler$(EXE)
BUILD     := build
WIN_BUILD := build-win
WIN_CXX   ?= x86_64-w64-mingw32-g++
WIN_FLAGS ?= -O2 -s -static -Wall -Wextra -Wpedantic -pthread
WIN_LIBS  ?= -lws2_32 -lpsapi -lshell32 -luser32

LIB_SRCS := \
	src/json.cpp \
	src/util.cpp \
	src/config.cpp \
	src/hardware.cpp \
	src/gguf.cpp \
	src/optimizer.cpp \
	src/registry.cpp \
	src/http.cpp \
	src/pc_control.cpp \
	src/engine.cpp \
	src/server.cpp

WEB_SRCS := web/index.html web/app.css web/app.js web/favicon.svg
WEB_CPP  := $(BUILD)/web_assets.cpp
WEB_OBJ  := $(BUILD)/web_assets.o

LIB_OBJS := $(patsubst src/%.cpp,$(BUILD)/%.o,$(LIB_SRCS)) $(WEB_OBJ)
MAIN_OBJ := $(BUILD)/main.o
TEST_BIN := $(BUILD)/test_unit$(EXE)
DEPS     := $(LIB_OBJS:.o=.d) $(MAIN_OBJ:.o=.d) $(BUILD)/test_unit.d

.PHONY: all clean install uninstall strip test test-unit test-e2e asan windows

all: $(TARGET)

$(TARGET): $(LIB_OBJS) $(MAIN_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(WEB_CPP): $(WEB_SRCS) scripts/embed_web.py | $(BUILD)
	$(PYTHON) scripts/embed_web.py $@

$(WEB_OBJ): $(WEB_CPP) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD)/%.o: src/%.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD)/test_unit.o: tests/test_unit.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD):
	mkdir -p $(BUILD)

strip: $(TARGET)
	strip $(TARGET)

$(TEST_BIN): $(LIB_OBJS) $(BUILD)/test_unit.o
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

test-unit: $(TEST_BIN)
	./$(TEST_BIN)

test-e2e: $(TARGET)
	$(PYTHON) tests/test_e2e.py ./$(TARGET)

test: test-unit test-e2e

# Build/cross-compile standalone Windows x64 executable (simpler.exe).
# On Linux/macOS defaults to x86_64-w64-mingw32-g++; override e.g. WIN_CXX="zig c++ -target x86_64-windows-gnu".
ifeq ($(OS),Windows_NT)
windows: $(TARGET)
else
windows: simpler.exe

simpler.exe: $(LIB_SRCS) src/main.cpp $(WEB_SRCS) scripts/embed_web.py
	mkdir -p $(WIN_BUILD)
	$(PYTHON) scripts/embed_web.py $(WIN_BUILD)/web_assets.cpp
	$(WIN_CXX) -std=c++17 -Iinclude $(WIN_FLAGS) $(LIB_SRCS) $(WIN_BUILD)/web_assets.cpp src/main.cpp -o simpler.exe $(WIN_LIBS)
endif

asan: clean
	$(MAKE) CXXFLAGS="-O1 -g -Wall -Wextra -Wpedantic -fsanitize=address,undefined -fno-omit-frame-pointer" \
	        LDFLAGS="-pthread -fsanitize=address,undefined" test

install: $(TARGET)
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 0755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/$(TARGET)

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(TARGET)

clean:
	rm -rf $(BUILD) $(WIN_BUILD) simpler simpler.exe

-include $(DEPS)
