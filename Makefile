AUDIO    := libpipewire-0.3 webrtc-audio-processing-1
QT       := Qt6Widgets
CXXFLAGS ?= -O2 -g -Wall -Wextra
CXXFLAGS += -std=c++17 -fPIC $(shell pkg-config --cflags $(AUDIO))
PREFIX   ?= $(HOME)/.local

all: mic-aec mic-aec-gui

build/aec_core.o: src/aec_core.cpp src/aec_core.hpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -c -o $@ $<

build/engine.o: src/engine.cpp src/engine.hpp src/aec_core.hpp src/ring.hpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -c -o $@ $<

mic-aec: src/main.cpp build/engine.o build/aec_core.o
	$(CXX) $(CXXFLAGS) -o $@ $^ $(shell pkg-config --libs $(AUDIO))

mic-aec-gui: src/gui.cpp build/engine.o build/aec_core.o
	$(CXX) $(CXXFLAGS) $(shell pkg-config --cflags $(QT)) -o $@ $^ \
		$(shell pkg-config --libs $(AUDIO) $(QT))

install: all
	install -Dm755 mic-aec $(PREFIX)/bin/mic-aec
	install -Dm755 mic-aec-gui $(PREFIX)/bin/mic-aec-gui
	install -Dm644 mic-aec.desktop $(PREFIX)/share/applications/mic-aec.desktop

uninstall:
	rm -f $(PREFIX)/bin/mic-aec $(PREFIX)/bin/mic-aec-gui $(PREFIX)/share/applications/mic-aec.desktop

compile_flags.txt: Makefile
	printf '%s\n' -std=c++17 $(shell pkg-config --cflags $(AUDIO) $(QT)) | tr ' ' '\n' | grep -v '^$$' > $@

clean:
	rm -rf build mic-aec mic-aec-gui

.PHONY: all install uninstall clean
