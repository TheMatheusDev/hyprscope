CXX ?= g++
PKG_CONFIG ?= pkg-config

HYPRPM_PKG_DIR := /var/cache/hyprpm/$(USER)/headersRoot/share/pkgconfig
ifeq ($(shell $(PKG_CONFIG) --exists hyprland 2>/dev/null && echo yes),yes)
	EFFECTIVE_PKG_CONFIG_PATH := $(PKG_CONFIG_PATH)
else
	EFFECTIVE_PKG_CONFIG_PATH := $(HYPRPM_PKG_DIR):$(PKG_CONFIG_PATH)
endif

CXXFLAGS := -shared -fPIC -O2 -std=c++23 -fno-gnu-unique -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter \
	$(shell PKG_CONFIG_PATH="$(EFFECTIVE_PKG_CONFIG_PATH)" $(PKG_CONFIG) --cflags hyprland pixman-1 libdrm)

TARGET := hyprscope.so
SRC := src/main.cpp

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRC)
	$(CXX) $(CXXFLAGS) -o $@ $<

clean:
	rm -f $(TARGET)
