TEMPLATE = app
TARGET = tst_asynclogwriter
QT = core
CONFIG += console c++17
CONFIG -= app_bundle
INCLUDEPATH += $$PWD/../../app
SOURCES += $$PWD/tst_asynclogwriter.cpp
HEADERS += $$PWD/../../app/diagnostics/asynclogwriter.h
