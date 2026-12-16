# ============================================================================
# Shock! - DVD-Video player / emulator
# Cross-platform makefile (Linux / Windows)
#
# Native Linux:
#   make
# Native Windows (MSYS2 / MinGW):
#   mingw32-make
# Cross-compile on Linux:
#   make TARGET_OS=windows CXX=x86_64-w64-mingw32-g++
#   (override SDL_CFLAGS/SDL_LIBS/FFMPEG_CFLAGS/FFMPEG_LIBS with Windows libs)
#
# Dependencies: SDL2, FFmpeg (avformat/avcodec/swscale/swresample/avutil),
#               zlib, OpenGL (Linux), OpenMP.
# ============================================================================

TARGET_OS ?= $(if $(filter Windows_NT,$(OS)),windows,linux)

CXX := g++
OPT := -O3 -DNDEBUG
OPENMP := -fopenmp

SDL_CFLAGS    := $(shell sdl2-config --cflags 2>/dev/null)
SDL_LIBS      := $(shell sdl2-config --libs 2>/dev/null)
FFMPEG_CFLAGS := $(shell pkg-config --cflags libavformat libavcodec libswscale libswresample libavutil 2>/dev/null)
FFMPEG_LIBS   := $(shell pkg-config --libs libavformat libavcodec libswscale libswresample libavutil 2>/dev/null)

ifeq ($(TARGET_OS),windows)
  TARGET := Shock-win64.exe
  PLATFORM_LIBS := -lz $(OPENMP)
  LDFLAGS := -static-libgcc -static-libstdc++
else
  TARGET := Shock-linux64
  PLATFORM_LIBS := -lGL -ldl -lz $(OPENMP)
  LDFLAGS :=
endif

CXXFLAGS := -Wall -Wextra $(OPT) -std=c++20 $(OPENMP) -Isrc -Ithirdparty \
            $(SDL_CFLAGS) $(FFMPEG_CFLAGS) -MMD -MP
LIBS := $(SDL_LIBS) $(PLATFORM_LIBS) $(FFMPEG_LIBS)

SRCS := src/main.cpp src/ui.cpp src/drive.cpp src/parser.cpp src/vm.cpp \
        src/vob_parser.cpp src/spu_parser.cpp src/png_writer.cpp src/cdg_decoder.cpp \
        src/image_loader.cpp \
        src/video_decoder.cpp src/audio_decoder.cpp src/upscaler.cpp \
        thirdparty/imgui.cpp thirdparty/imgui_draw.cpp \
        thirdparty/imgui_widgets.cpp thirdparty/imgui_tables.cpp \
        thirdparty/imgui_impl_sdl2.cpp thirdparty/imgui_impl_sdlrenderer2.cpp

OBJS := $(SRCS:.cpp=.o)
DEPS := $(OBJS:.o=.d)

.PHONY: all clean native linux32 windows windows32

all: $(TARGET)
	@echo "Successfully builded!"

native: CXXFLAGS += -march=native
native: clean all

# 32-bit builds (need 32-bit dev libraries installed)
linux32: TARGET := Shock-linux32
linux32: CXXFLAGS += -m32
linux32: LDFLAGS += -m32
linux32: clean all

windows:
	$(MAKE) TARGET_OS=windows CXX=x86_64-w64-mingw32-g++ all

windows32:
	$(MAKE) TARGET_OS=windows TARGET=Shock-win32.exe CXX=i686-w64-mingw32-g++ all

$(TARGET): $(OBJS)
	$(CXX) -o $@ $^ $(LDFLAGS) $(LIBS)

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(DEPS) $(TARGET) Shock.exe Shock-win64.exe Shock-win32.exe Shock Shock-linux64 Shock-linux32

-include $(DEPS)
