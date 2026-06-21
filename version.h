// Version configuration - manually edit major/minor
// Micro (build number) is auto-incremented by the Makefile
#define VERSION_MAJOR 1
#define VERSION_MINOR 0

// BUILD_NUMBER and BUILD_DATE are injected by the Makefile via -D flags
#ifndef BUILD_NUMBER
#define BUILD_NUMBER 0
#endif

#ifndef BUILD_DATE
#define BUILD_DATE "unknown"
#endif

#define _STR(x) #x
#define STR(x) _STR(x)
#define VERSION_STRING STR(VERSION_MAJOR) "." STR(VERSION_MINOR) "." STR(BUILD_NUMBER)
