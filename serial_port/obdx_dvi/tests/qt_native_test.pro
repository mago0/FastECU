QT += core gui widgets serialport
CONFIG += console c++11
CONFIG -= app_bundle
TARGET = qt_native_tests
include(../native_transport.pri)
DEFINES += FASTECU_OBDX_TESTING
SOURCES += qt_native_test.cpp ../../serial_port_actions_direct.cpp ../../J2534_linux.cpp
HEADERS += ../../serial_port_actions_direct.h ../../J2534_linux.h
