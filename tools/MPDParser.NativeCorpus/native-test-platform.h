#ifndef MPD_NATIVE_TEST_PLATFORM_H
#define MPD_NATIVE_TEST_PLATFORM_H

#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wchar.h>

typedef wchar_t test_path_char;
typedef HMODULE test_library;
typedef FARPROC test_symbol;
#define test_main wmain
#define TEST_PATH(text) L##text
#define test_path_compare wcscmp
#define test_path_open _wfopen
#define test_library_symbol GetProcAddress
#define test_library_close FreeLibrary

static inline test_library test_library_open(const test_path_char *path)
{
    return LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
}
#else
#include <dlfcn.h>

typedef char test_path_char;
typedef void *test_library;
typedef void *test_symbol;
#define test_main main
#define TEST_PATH(text) text
#define test_path_compare strcmp
#define test_path_open fopen
#define test_library_symbol dlsym
#define test_library_close dlclose

static inline test_library test_library_open(const test_path_char *path)
{
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}
#endif

static inline void test_clear_bytes(void *memory, size_t count)
{
    /* Keep the overwrite observable when the test frees its input next. */
    volatile unsigned char *bytes = memory;
    while (count != 0) {
        *bytes++ = 0;
        --count;
    }
}

#endif
