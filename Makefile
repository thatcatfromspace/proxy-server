CXXFLAGS ?= -O2 -g
override CXXFLAGS += -std=c++17 -Wall -Wextra -pthread -MMD -MP -I.
PREFIX ?= /usr/local

# Set to "address,undefined" or "thread" to look for memory errors or data races.
SANITIZE ?=
ifneq ($(SANITIZE),)
override CXXFLAGS += -fsanitize=$(SANITIZE) -fno-omit-frame-pointer
endif

BUILD ?= build
TARGET ?= proxy-server
LIB_OBJS = $(patsubst src/%.cpp,$(BUILD)/%.o,$(wildcard src/*.cpp))
OBJS = $(BUILD)/main.o $(LIB_OBJS)
UNIT_TEST = $(BUILD)/unit_test

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $^

$(UNIT_TEST): $(BUILD)/unit_test.o $(LIB_OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $^

$(BUILD)/%.o: src/%.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/%.o: tests/%.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/main.o: main.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD):
	mkdir -p $@

test: $(TARGET) $(UNIT_TEST)
	./$(UNIT_TEST)
	PROXY=./$(TARGET) python3 tests/integration_test.py

install: $(TARGET)
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/proxy-server

clean:
	rm -rf $(BUILD) $(TARGET)

.PHONY: all test install clean

-include $(wildcard $(BUILD)/*.d)
