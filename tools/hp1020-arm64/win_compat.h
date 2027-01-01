#ifndef HP1020_WIN_COMPAT_H
#define HP1020_WIN_COMPAT_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/types.h>
#include <io.h>
#include <fcntl.h>

/* Belt-and-suspenders: force binary flag on fopen() calls so Windows never stops on 0x1A or translates LF/CRLF. */
static inline FILE *hp1020_fopen(const char *path, const char *mode) {
    char bmode[16];
    if (mode && !strchr(mode, 'b') && !strchr(mode, 't')) {
        size_t len = strlen(mode);
        if (len + 1 < sizeof(bmode)) {
            memcpy(bmode, mode, len);
            bmode[len] = 'b';
            bmode[len + 1] = '\0';
            return fopen(path, bmode);
        }
    }
    return fopen(path, mode);
}
#define fopen hp1020_fopen

/* Force binary mode on stdin/stdout and default fopen() mode so PBM (P4), firmware,
 * and ZjStream I/O are never corrupted by CRLF/Ctrl-Z text-mode translation. */
#ifdef _MSC_VER
#pragma section(".CRT$XCU", read)
static void __cdecl hp1020_win_bin_stdio(void) {
    _set_fmode(_O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
}
__declspec(allocate(".CRT$XCU")) __attribute__((used))
void (__cdecl *hp1020_win_bin_stdio_ptr)(void) = hp1020_win_bin_stdio;
#pragma comment(linker, "/include:hp1020_win_bin_stdio_ptr")
#elif defined(__GNUC__)
__attribute__((constructor)) static void hp1020_win_bin_stdio(void) {
    _set_fmode(_O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
}
#endif

#ifndef __MINGW32__

#ifndef htonl
#define htonl(x) __builtin_bswap32((uint32_t)(x))
#endif
#ifndef ntohl
#define ntohl(x) __builtin_bswap32((uint32_t)(x))
#endif
#ifndef htons
#define htons(x) __builtin_bswap16((uint16_t)(x))
#endif
#ifndef ntohs
#define ntohs(x) __builtin_bswap16((uint16_t)(x))
#endif

#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif

static char *optarg = NULL;
static int optind = 1;
static int opterr = 1;
static int optopt = 0;

static int getopt(int argc, char *const argv[], const char *optstring) {
    static int sp = 1;
    int c;
    const char *cp;

    if (sp == 1) {
        if (optind >= argc || argv[optind][0] != '-' || argv[optind][1] == '\0') {
            return -1;
        }
        if (strcmp(argv[optind], "--") == 0) {
            optind++;
            return -1;
        }
    }
    optopt = c = argv[optind][sp];
    if (c == ':' || (cp = strchr(optstring, c)) == NULL) {
        if (argv[optind][++sp] == '\0') {
            optind++;
            sp = 1;
        }
        return '?';
    }
    if (*++cp == ':') {
        if (argv[optind][sp + 1] != '\0') {
            optarg = (char *)&argv[optind++][sp + 1];
        } else if (++optind >= argc) {
            sp = 1;
            return '?';
        } else {
            optarg = (char *)argv[optind++];
        }
        sp = 1;
    } else {
        if (argv[optind][++sp] == '\0') {
            sp = 1;
            optind++;
        }
        optarg = NULL;
    }
    return c;
}

#endif /* !__MINGW32__ */

#endif /* HP1020_WIN_COMPAT_H */
