QT += core widgets sql concurrent testlib
CONFIG += console release c++11
CONFIG -= debug
TARGET = hnCompatibility
SDK = ../..
INCLUDEPATH += $$SDK/include $$SDK/include/tools $$SDK/include/items $$SDK/src $$SDK/third_party/ImagePackSDK/include $$(SdkLocalCv)/include
SOURCES += hnCompatibility.cpp
LIBS += -L../../../bin/Release-X64 -lTunnelViewerSDK -L$$(SdkLocalCv)/lib -lopencv_world320
QMAKE_CXXFLAGS += /utf-8


PRE_TARGETDEPS += ../../../bin/Release-X64/TunnelViewerSDK.lib
