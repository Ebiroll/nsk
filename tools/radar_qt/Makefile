# The Qt viewer for A121 sparse IQ frames (docs/A121.md). Needs Qt 6 (qt6-base-dev) or Qt 5.
QT := $(shell pkg-config --exists Qt6Widgets && echo Qt6Widgets || echo Qt5Widgets)
radar_qt: radar_qt.cpp
	g++ -std=c++17 -O2 -fPIC $< -o $@ $$(pkg-config --cflags --libs $(QT)) -lpthread
clean:
	rm -f radar_qt
