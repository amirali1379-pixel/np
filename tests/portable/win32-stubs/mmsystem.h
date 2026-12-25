#ifndef TESTS_PORTABLE_WIN32_STUBS_MMSYSTEM_H
#define TESTS_PORTABLE_WIN32_STUBS_MMSYSTEM_H
#include "windows.h"
#define TIMERR_NOERROR 0u
UINT timeBeginPeriod(UINT period);
UINT timeEndPeriod(UINT period);
#endif
