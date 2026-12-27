QT += testlib network concurrent
QT -= gui
CONFIG += console testcase c++11
INCLUDEPATH += ../src
SOURCES += regressions.cpp $$files($$PWD/../src/pkcs11_*.cpp)
SOURCES += ../src/tokensession.cpp
HEADERS += ../src/tokensession.h
