# Cross-build for Windows (x86_64) with mingw-w64.
# First time: ./build-deps.sh  (builds WebRTC AudioProcessing for Windows into deps/prefix)
CXX      := x86_64-w64-mingw32-g++
WINDRES  := x86_64-w64-mingw32-windres
STRIP    := x86_64-w64-mingw32-strip
DEPS     := deps/prefix
ABSL     := $(wildcard deps/build-win/subprojects/abseil-cpp-*)
ABSL_SRC := $(wildcard deps/webrtc-audio-processing/subprojects/abseil-cpp-*)

CXXFLAGS := -O2 -std=c++17 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
            -municode -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN \
            -I../src -Isrc -I$(DEPS)/include/webrtc-audio-processing-1 -I$(ABSL_SRC) \
            -DWEBRTC_LIBRARY_IMPL -DWEBRTC_WIN -DNOMINMAX -D_USE_MATH_DEFINES -fext-numeric-literals -include cstdint
LDFLAGS  := -static -static-libgcc -static-libstdc++ -municode -mwindows
LIBS     := -L$(DEPS)/lib -lwebrtc-audio-processing-1 \
            $(patsubst %,-L%,$(sort $(dir $(wildcard $(ABSL)/*.a)))) \
            -Wl,--start-group $(patsubst $(ABSL)/lib%.a,-l%,$(wildcard $(ABSL)/*.a)) -Wl,--end-group \
            -lole32 -luuid -lcomctl32 -lshell32 -ladvapi32 -lavrt -lwinmm -luser32 -lgdi32

OBJS := build/aec_core.o build/wasapi_engine.o build/gui_win.o build/app.res.o

mic-aec.exe: $(OBJS)
	$(CXX) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)
	$(STRIP) $@

build/aec_core.o: ../src/aec_core.cpp ../src/aec_core.hpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -c -o $@ $<

build/wasapi_engine.o: src/wasapi_engine.cpp src/wasapi_engine.hpp ../src/aec_core.hpp ../src/ring.hpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -c -o $@ $<

build/gui_win.o: src/gui_win.cpp src/wasapi_engine.hpp ../src/aec_core.hpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -c -o $@ $<

build/app.res.o: res/app.rc res/app.ico res/app.manifest
	@mkdir -p build
	$(WINDRES) -O coff -o $@ res/app.rc

clean:
	rm -rf build mic-aec.exe

.PHONY: clean
