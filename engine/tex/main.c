/* The command line of NuTeX: one engine, the TeX core in this directory (docs/tex-core-roadmap.md). Its commands are shaped like
 * Typst's, a word first and the options after it:
 *
 *     nutex build [options] doc.tex       a LaTeX document, built once from the cached LaTeX format
 *     nutex watch [options] doc.tex       stay alive and rebuild when the document's directory changes
 *     nutex serve [options] doc.tex       stay alive and rebuild on "build" lines from stdin
 *     nutex update                        pin TeX Live's current catalogue (texlive.c)
 *     nutex bibtex FILE.aux               NuTeX's BibTeX alone (bibbuild.c)
 *     nutex biber FILE.bcf                NuTeX's Biber alone (biberbuild.c)
 *     nutex nuindex [options] FILE.idx    nuindex, NuTeX's index program, alone (idxbuild.c)
 *     nutex mf [options] -- LINE...       one run of NuTeX's METAFONT (mf_tool.c)
 *     nutex help [COMMAND]                the overview, or the options of COMMAND
 *     nutex build --ini file.tex          INITEX, for the engine's tests: no format is loaded
 *     nutex texlive-verify FILE SIGNATURE for the tests, and not in the help: an OpenPGP signature checked with TeX Live's key
 *
 * Every mistake on the command line is one line on stderr saying what is wrong, and exit status 2.
 *
 * There is no fallback to another TeX program: what the engine cannot do is an explicit error. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "bibtex.h"
#include "biberbuild.h"
#include "idxbuild.h"
#include "core.h"
#include "stop.h"
#include "mf_tool.h"
#include "texlive.h"

/* The file a document's output goes to when no option names it: the job name (or the name of the input without its
 * directory and its .tex) with `suffix`, in the output directory (or the current one). A new string. */
static char *default_output(const char *input, const char *jobname, const char *output_dir, const char *suffix) {
    const char *stem = jobname;
    size_t stem_length;
    if (stem) {
        stem_length = strlen(stem);
    } else {
        const char *slash = strrchr(input, '/');
        if (slash) {
            stem = slash + 1;
        } else {
            stem = input;
        }
        stem_length = strlen(stem);
        if (stem_length > 4 && !strcmp(stem + stem_length - 4, ".tex")) {
            stem_length -= 4;
        }
    }
    const char *dir = output_dir;
    if (!dir) {
        dir = ".";
    }
    size_t size = strlen(dir) + 1 + stem_length + strlen(suffix) + 1;
    char *path = malloc(size);
    if (!path) {
        fputs("NuTeX: out of memory\n", stderr);
        exit(2);
    }
    snprintf(path, size, "%s/%.*s%s", dir, (int)stem_length, stem, suffix);
    return path;
}

/* ---- nutex watch: sleep until the directory of the input (or a directory in it, where \input files and images commonly
 * live) changes. Directories are watched so that a save by rename is seen. Dependencies elsewhere are caught by the
 * fallback timeout. ---- */

#define WATCH_FALLBACK_MS 500
#define WATCH_SETTLE_NS 1000000L            /* a save is often several events: wait for them before building */
#define WATCH_POLL_NS 100000000L            /* without inotify: look again after this long */

/* The directory part of a path, as a new string; "." when the path has none. NULL when memory runs out. */
static char *directory_of(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash) {
        return strdup(".");
    }
    if (slash == path) {
        return strdup("/");
    }
    size_t length = (size_t)(slash - path);
    char *dir = malloc(length + 1);
    if (!dir) {
        return NULL;
    }
    memcpy(dir, path, length);
    dir[length] = 0;
    return dir;
}

/* Returns an inotify descriptor watching the input's directory and its immediate subdirectories, or -1 when that is not
 * possible (watch_wait then polls on a timer). */
static int watch_open(const char *input) {
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    char *dir = directory_of(input);
    if (!dir) {
        close(fd);
        return -1;
    }
    const uint32_t mask = IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_CREATE | IN_DELETE | IN_ATTRIB;
    if (inotify_add_watch(fd, dir, mask) < 0) {
        fprintf(stderr, "NuTeX: cannot watch %s: %s\n", dir, strerror(errno));
        free(dir);
        close(fd);
        return -1;
    }
    DIR *d = opendir(dir);
    if (d) {
        for (;;) {
            struct dirent *entry = readdir(d);
            if (!entry) {
                break;
            }
            if (entry->d_name[0] == '.') {
                continue;
            }
            size_t size = strlen(dir) + strlen(entry->d_name) + 2;
            char *path = malloc(size);
            if (!path) {
                break;
            }
            snprintf(path, size, "%s/%s", dir, entry->d_name);
            struct stat st;
            if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
                /* a subdirectory that cannot be watched is left to the fallback timeout */
                inotify_add_watch(fd, path, mask);
            }
            free(path);
        }
        closedir(d);
    }
    free(dir);
    return fd;
}

/* Sleeps `ns` (under a second), less when a signal comes that ends the process (stop.h). */
static void sleep_ns(long ns) {
    struct pollfd none = {-1, 0, 0};
    int wait_ms = (int)((ns + 999999) / 1000000);
    if (stop_poll(&none, wait_ms) < 0 && errno != EINTR) {
        fprintf(stderr, "NuTeX: sleeping: %s\n", strerror(errno));
    }
}

/* Waits for a change of the watched files on `fd` (-1: a while), or a signal (stop.h): the caller looks at stop_signal. */
static void watch_wait(int fd) {
    if (fd < 0) {
        sleep_ns(WATCH_POLL_NS);
        return;
    }
    struct pollfd p = {fd, POLLIN, 0};
    int ready;
    do {
        ready = stop_poll(&p, WATCH_FALLBACK_MS);
    } while (ready < 0 && errno == EINTR && stop_signal() == 0);
    if (stop_signal() != 0) {
        return;
    }
    if (ready <= 0) {
        return;                             /* the fallback timeout (or an error): build and see */
    }
    sleep_ns(WATCH_SETTLE_NS);
    char drain[4096];
    while (read(fd, drain, sizeof drain) > 0) {
    }
}


/* ---- the commands ---- */

typedef enum {
    COMMAND_BUILD,
    COMMAND_WATCH,
    COMMAND_SERVE,
    COMMAND_UPDATE,
    COMMAND_BIBTEX,
    COMMAND_BIBER,
    COMMAND_NUINDEX,
    COMMAND_MF,
    COMMAND_HELP,
    COMMAND_TEXLIVE_VERIFY,
} Command;

typedef struct {
    const char *name;
    Command command;
} CommandName;

static const CommandName COMMANDS[] = {
    {"build", COMMAND_BUILD},
    {"watch", COMMAND_WATCH},
    {"serve", COMMAND_SERVE},
    {"update", COMMAND_UPDATE},
    {"bibtex", COMMAND_BIBTEX},
    {"biber", COMMAND_BIBER},
    {"nuindex", COMMAND_NUINDEX},
    {"mf", COMMAND_MF},
    {"help", COMMAND_HELP},
    {"texlive-verify", COMMAND_TEXLIVE_VERIFY},
};

#define COMMAND_COUNT (sizeof COMMANDS / sizeof COMMANDS[0])

/* The command called `name`; false when there is none. */
static bool find_command(const char *name, Command *command) {
    for (size_t k = 0; k < COMMAND_COUNT; ++k) {
        if (!strcmp(COMMANDS[k].name, name)) {
            *command = COMMANDS[k].command;
            return true;
        }
    }
    return false;
}

static const char *command_name(Command command) {
    for (size_t k = 0; k < COMMAND_COUNT; ++k) {
        if (COMMANDS[k].command == command) {
            return COMMANDS[k].name;
        }
    }
    return "?";
}

/* ---- the options of build, watch and serve: one table for the parser and the help ---- */

typedef enum {
    OPTION_OUTPUT,
    OPTION_LOG,
    OPTION_JOBNAME,
    OPTION_OUTPUT_DIR,
    OPTION_DRAFT,
    OPTION_SHELL_ESCAPE,
    OPTION_STATS,
    OPTION_NO_SESSION,
    OPTION_OFFLINE,
    OPTION_BUILD_TIMEOUT,
    OPTION_INTERRUPT_ON_INPUT,
    OPTION_INI,
    OPTION_ETEX,
    OPTION_CENSUS,
    OPTION_FMT,
    OPTION_DUMP_FORMAT,
    OPTION_SESSION,
    OPTION_COUNT,
} OptionId;

/* The commands an option belongs to (OptionInfo.commands). */
#define FOR_BUILD 1u
#define FOR_WATCH 2u
#define FOR_SERVE 4u
#define FOR_ALL (FOR_BUILD | FOR_WATCH | FOR_SERVE)

typedef struct {
    OptionId id;
    const char *name;
    const char *value;          /* the name of its value in the help; NULL for a switch */
    unsigned commands;          /* FOR_BUILD, FOR_WATCH, FOR_SERVE */
    bool engine_test;           /* listed apart in the help, under "For the engine's tests" */
    const char *help;           /* each '\n' starts a line under the first, in the same column */
} OptionInfo;

/* In the order of OptionId (each entry's id is its index). */
static const OptionInfo OPTIONS[OPTION_COUNT] = {
    {OPTION_OUTPUT, "-o", "FILE", FOR_ALL, false, "write the PDF to FILE (default: the job name with .pdf)"},
    {OPTION_LOG, "--log", "FILE", FOR_ALL, false,
     "write the transcript to FILE (default: the job name with .log); errors are also printed"},
    {OPTION_JOBNAME, "--jobname", "NAME", FOR_ALL, false, "the job name (default: the name of INPUT without its directory and .tex)"},
    {OPTION_OUTPUT_DIR, "--output-dir", "DIR", FOR_ALL, false,
     "the directory of the files the document writes, and of the PDF and the transcript when\n"
     "-o and --log do not name them (default: the current directory)"},
    {OPTION_DRAFT, "--draft", NULL, FOR_ALL, false,
     "draw an undefined control sequence in red, and write the files of a build whose only\n"
     "errors are undefined control sequences (not pdfTeX's behaviour); any other error fails\n"
     "the build as without the option"},
    {OPTION_SHELL_ESCAPE, "--shell-escape", NULL, FOR_ALL, false,
     "let \\write18 run any shell command, as pdfTeX's -shell-escape does (off by default:\n"
     "the command is not run, and the log says \"disabled\"). A command runs in a sandbox\n"
     "that sees the build's files; what it writes in the current directory is kept as the\n"
     "build's other files are, and it is run again only when what it read has changed"},
    {OPTION_STATS, "--stats", NULL, FOR_ALL, false, "print build statistics as JSON"},
    {OPTION_NO_SESSION, "--no-session", NULL, FOR_ALL, false,
     "neither load nor save the session (by default the state after a build is saved in\n"
     "~/.cache/nutex, and the next run of the same document starts from it: its first build is warm)"},
    {OPTION_OFFLINE, "--offline", NULL, FOR_ALL, false,
     "never use the network (NUTEX_OFFLINE=1): a file of TeX Live not fetched yet is an error"},
    {OPTION_BUILD_TIMEOUT, "--build-timeout", "MS", FOR_WATCH | FOR_SERVE, false,
     "abandon a build that has worked for more than MS milliseconds (its status is 130)"},
    {OPTION_INTERRUPT_ON_INPUT, "--interrupt-on-input", NULL, FOR_SERVE, false, "abandon a build as soon as a request arrives on stdin"},
    {OPTION_INI, "--ini", NULL, FOR_BUILD | FOR_SERVE, true,
     "INITEX: no format is loaded, and only the files asked for are written (without --log\n"
     "the transcript goes to stdout)"},
    {OPTION_ETEX, "--etex", NULL, FOR_BUILD | FOR_SERVE, true, "with --ini: e-TeX's extensions"},
    {OPTION_CENSUS, "--census", NULL, FOR_BUILD, true, "with --ini: treat unimplemented primitives as \\relax, count them and go on"},
    {OPTION_FMT, "--fmt", "FILE", FOR_ALL, true, "load the format FILE instead of the cached LaTeX format"},
    {OPTION_DUMP_FORMAT, "--dump-format", "FILE", FOR_BUILD, true, "with --ini: write the format that \\dump makes to FILE"},
    {OPTION_SESSION, "--session", NULL, FOR_ALL, true,
     "load and save the session where it is off by default (with --ini, or under NUTEX_SESSION=0)"},
};

/* The column of the text of an option, and of a command in the overview. */
#define HELP_COLUMN 24

static unsigned command_bit(Command command) {
    switch (command) {
    case COMMAND_BUILD:
        return FOR_BUILD;
    case COMMAND_WATCH:
        return FOR_WATCH;
    case COMMAND_SERVE:
        return FOR_SERVE;
    case COMMAND_UPDATE:
        return 0;
    case COMMAND_BIBTEX:
        return 0;
    case COMMAND_BIBER:
        return 0;
    case COMMAND_NUINDEX:
        return 0;
    case COMMAND_MF:
        return 0;
    case COMMAND_HELP:
        return 0;
    case COMMAND_TEXLIVE_VERIFY:
        return 0;
    }
    return 0;
}

/* Prints `left` and then `text` from HELP_COLUMN on, each '\n' of `text` starting a line in that column. Errors of the stream
 * are reported by help_end. */
static void help_row(const char *left, const char *text) {
    int width = printf("  %s", left);
    if (width < 0) {
        return;
    }
    if (width >= HELP_COLUMN) {
        putchar('\n');
        width = 0;
    }
    printf("%*s", HELP_COLUMN - width, "");
    for (const char *c = text; *c != 0; ++c) {
        putchar(*c);
        if (*c == '\n') {
            printf("%*s", HELP_COLUMN, "");
        }
    }
    putchar('\n');
}

static void option_rows(unsigned bit, bool engine_test) {
    for (size_t k = 0; k < OPTION_COUNT; ++k) {
        const OptionInfo *o = &OPTIONS[k];
        if ((o->commands & bit) == 0) {
            continue;
        }
        if (o->engine_test != engine_test) {
            continue;
        }
        char left[64];
        if (o->value) {
            snprintf(left, sizeof left, "%s %s", o->name, o->value);
        } else {
            snprintf(left, sizeof left, "%s", o->name);
        }
        help_row(left, o->help);
    }
}

static const char NEVER_FALLS_BACK[] = "NuTeX never runs another TeX program: what it cannot do is an explicit error.\n";

/* The status of a help printed on stdout: 0, or 2 when it could not be written. */
static int help_end(void) {
    if (fflush(stdout) != 0 || ferror(stdout)) {
        fprintf(stderr, "NuTeX: cannot write the help to stdout: %s\n", strerror(errno));
        return 2;
    }
    return 0;
}

/* The column of the text of a command in the overview. */
#define OVERVIEW_COLUMN 29

/* Whether the overview may use colour: stdout is a terminal, NO_COLOR is unset or empty (no-color.org), and TERM is not "dumb". */
static bool overview_colour(void) {
    if (!isatty(STDOUT_FILENO)) {
        return false;
    }
    const char *no_colour = getenv("NO_COLOR");
    if (no_colour != NULL && no_colour[0] != 0) {
        return false;
    }
    const char *term = getenv("TERM");
    if (term == NULL) {
        return false;
    }
    if (strcmp(term, "dumb") == 0) {
        return false;
    }
    return true;
}

/* `text` in bold, when `colour`. */
static void overview_bold(bool colour, const char *text) {
    if (colour) {
        printf("\033[1m%s\033[0m", text);
    } else {
        fputs(text, stdout);
    }
}

/* A row of the overview: `command` (cyan, when `colour`) and then `text` from OVERVIEW_COLUMN on. */
static void overview_row(bool colour, const char *command, const char *text) {
    int width = (int)strlen(command) + 2;
    if (colour) {
        printf("  \033[36m%s\033[0m", command);
    } else {
        printf("  %s", command);
    }
    if (width >= OVERVIEW_COLUMN) {
        putchar('\n');
        width = 0;
    }
    printf("%*s%s\n", OVERVIEW_COLUMN - width, "", text);
}

/* The closing line of the overview and of `nutex help tools`: where to look next. */
static void overview_more(bool colour, const char *first_label, const char *first, const char *second_label, const char *second) {
    if (colour) {
        printf("%s \033[36m%s\033[0m  \302\267  %s \033[36m%s\033[0m\n", first_label, first, second_label, second);
    } else {
        printf("%s %s  \302\267  %s %s\n", first_label, first, second_label, second);
    }
}

/* `nutex`, `nutex --help`, `nutex help`: the everyday commands. (The tools are in `nutex help tools`; nutex mf, for the engine's
 * tests, is left out.) */
static int overview(void) {
    bool colour = overview_colour();
    overview_bold(colour, "NuTeX");
    fputs(", an incremental LaTeX compiler\n", stdout);
    overview_row(colour, "nutex build paper.tex", "build once, writes paper.pdf");
    overview_row(colour, "nutex watch paper.tex", "rebuild whenever a file changes");
    overview_row(colour, "nutex serve paper.tex", "rebuild on request, for editors");
    putchar('\n');
    overview_more(colour, "Tools:", "nutex help tools", "Options:", "nutex help build");
    return help_end();
}

/* `nutex help tools`: NuTeX's own programs, run alone, and the update of TeX Live. */
static int tools_help(void) {
    bool colour = overview_colour();
    overview_bold(colour, "NuTeX's tools");
    putchar('\n');
    overview_row(colour, "nutex biber   FILE.bcf", "Biber");
    overview_row(colour, "nutex bibtex  FILE.aux", "BibTeX");
    overview_row(colour, "nutex nuindex FILE.idx", "the index program (makeindex's behaviour)");
    overview_row(colour, "nutex update", "use TeX Live's latest packages");
    putchar('\n');
    overview_more(colour, "Options:", "nutex help biber", "Commands:", "nutex help");
    return help_end();
}

/* The options of build, watch or serve, and the line that ends every help. */
static int option_help(Command command) {
    unsigned bit = command_bit(command);
    fputs("\n"
          "Options:\n",
          stdout);
    option_rows(bit, false);
    fputs("\n"
          "For the engine's tests:\n",
          stdout);
    option_rows(bit, true);
    fputs("\n", stdout);
    fputs(NEVER_FALLS_BACK, stdout);
    return help_end();
}

/* `nutex help COMMAND`, `nutex COMMAND --help`: what COMMAND does and its options. */
static int command_help(Command command) {
    switch (command) {
    case COMMAND_BUILD:
        fputs("Usage: nutex build [options] INPUT.tex\n"
              "\n"
              "Builds INPUT.tex, a LaTeX document, once. The LaTeX format is built once and cached in ~/.cache/nutex.\n"
              "A build with an error leaves every file of the last good build alone, the PDF, the transcript and the .aux,\n"
              ".bbl ... (its own transcript is LOG.failed).\n",
              stdout);
        return option_help(command);
    case COMMAND_WATCH:
        fputs("Usage: nutex watch [options] INPUT.tex\n"
              "\n"
              "Builds INPUT.tex, then builds it again whenever a file in its directory, or in a directory just inside it,\n"
              "changes; a change elsewhere is seen within half a second. A build with an error leaves every file of the\n"
              "last good build alone, the PDF, the transcript and the .aux, .bbl ... (its own transcript is LOG.failed).\n"
              "Ctrl-C ends.\n",
              stdout);
        return option_help(command);
    case COMMAND_SERVE:
        fputs("Usage: nutex serve [options] INPUT.tex\n"
              "\n"
              "Builds INPUT.tex, then reads requests from stdin and answers on stdout: \"build\" builds it again, \"quit\"\n"
              "ends. This is how an editor drives NuTeX. A build with an error leaves every file of the last good build\n"
              "alone, the PDF, the transcript and the .aux, .bbl ... (its own transcript is LOG.failed).\n",
              stdout);
        return option_help(command);
    case COMMAND_UPDATE:
        fputs("Usage: nutex update\n"
              "\n"
              "Pins TeX Live's current catalogue. The files of TeX Live are fetched on first use into the cache\n"
              "(~/.cache/nutex, or NUTEX_CACHE_DIR), from the catalogue pinned then, so a document reads the same files\n"
              "until the next update. NUTEX_TEXMF names a tree on disk instead.\n"
              "\n",
              stdout);
        fputs(NEVER_FALLS_BACK, stdout);
        return help_end();
    case COMMAND_BIBTEX:
        fputs("Usage: nutex bibtex FILE.aux\n"
              "\n"
              "Runs NuTeX's BibTeX alone on FILE.aux, as the bibtex program does: the .bbl and the .blg are written beside\n"
              "it. A build runs it by itself when the .aux asks.\n"
              "\n",
              stdout);
        fputs(NEVER_FALLS_BACK, stdout);
        return help_end();
    case COMMAND_BIBER:
        fputs("Usage: nutex biber [--output-directory DIR] FILE[.bcf]\n"
              "\n"
              "Runs NuTeX's Biber alone on the control file FILE.bcf that biblatex wrote, as the biber program does: the\n"
              "data files are found as Biber finds them (beside the control file, then in the TeX tree), and FILE.bbl and\n"
              "FILE.blg are written beside it (or in DIR). A build runs it by itself when a pass writes a .bcf.\n"
              "\n",
              stdout);
        fputs(NEVER_FALLS_BACK, stdout);
        return help_end();
    case COMMAND_NUINDEX:
        fputs("Usage: nutex nuindex [-ilqrcgL] [-U lang] [-s sty] [-o ind] [-t log] [-p num] [idx0 idx1 ...]\n"
              "\n"
              "Runs nuindex, NuTeX's index program, alone. By default it behaves as TeX Live's makeindex, with its\n"
              "options, files and messages: the .ind and the .ilg are written beside the first input (or as -o and -t\n"
              "say), and a style file (-s) is found in the current directory, then in the TeX tree. A build runs it by\n"
              "itself when a document writes an index and reads its output (see README.md).\n"
              "\n"
              "  -U LANG   sort and group by the Unicode collation of LANG, a babel language (swedish) or a locale (sv,\n"
              "            de_phonebook): as Biber sorts. The style key sort_locale \"LANG\" does the same.\n"
              "  -L        the same with the language of the process's locale (LC_ALL, LC_COLLATE, LANG); in the C\n"
              "            locale, makeindex's order\n"
              "\n",
              stdout);
        fputs(NEVER_FALLS_BACK, stdout);
        return help_end();
    case COMMAND_MF:
        fputs("Usage: nutex mf [--echo] [--pk] [--mem N] [--date MIN,DAY,MONTH,YEAR] [--dir DIR]... [--out DIR] -- LINE...\n"
              "\n"
              "One run of NuTeX's METAFONT, for the engine's tests. The LINEs are what is typed at the terminal; METAFONT\n"
              "reads the files it names from the DIRs (the first that has it) and writes its files into --out (default:\n"
              "the current directory). With --pk, each GF file written is also packed into a PK file beside it. The exit\n"
              "status is METAFONT's history (0 spotless, 1 warning, 2 error, 3 fatal).\n"
              "\n",
              stdout);
        fputs(NEVER_FALLS_BACK, stdout);
        return help_end();
    case COMMAND_HELP:
        fputs("Usage: nutex help [COMMAND | tools]\n"
              "\n"
              "Prints the everyday commands, NuTeX's tools (tools), or what COMMAND does and its options.\n",
              stdout);
        return help_end();
    case COMMAND_TEXLIVE_VERIFY:
        fputs("Usage: nutex texlive-verify FILE SIGNATURE\n"
              "\n"
              "For the tests: checks the OpenPGP signature SIGNATURE of FILE with TeX Live's key (exit status 0 when valid).\n",
              stdout);
        return help_end();
    }
    return help_end();
}

/* A mistake on the command line: one line on stderr, and the exit status 2. */
static int usage_error(const char *format, ...) __attribute__((format(printf, 1, 2)));
static int usage_error(const char *format, ...) {
    va_list args;
    va_start(args, format);
    fputs("NuTeX: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    return 2;
}

static bool is_help(const char *arg) {
    if (!strcmp(arg, "--help")) {
        return true;
    }
    if (!strcmp(arg, "-h")) {
        return true;
    }
    return false;
}

/* Whether `ms` is a whole number of milliseconds above 0. */
static bool is_milliseconds(const char *ms) {
    if (*ms < '0' || *ms > '9') {
        return false;
    }
    errno = 0;
    char *end = NULL;
    long value = strtol(ms, &end, 10);
    if (errno != 0) {
        return false;
    }
    if (*end != 0) {
        return false;
    }
    if (value <= 0) {
        return false;
    }
    return true;
}

static bool set_environment(const char *name, const char *value) {
    if (setenv(name, value, 1) != 0) {
        fprintf(stderr, "NuTeX: cannot set %s: %s\n", name, strerror(errno));
        return false;
    }
    return true;
}

/* `nutex build|watch|serve [options] INPUT.tex`: `args` are the `count` arguments after the command. */
static int build_command(Command command, int count, char **args) {
    const char *name = command_name(command);
    unsigned bit = command_bit(command);
    bool given[OPTION_COUNT] = {false};
    const char *values[OPTION_COUNT] = {NULL};
    const char *input = NULL;
    for (int i = 0; i < count; ++i) {
        const char *arg = args[i];
        if (is_help(arg)) {
            return command_help(command);
        }
        if (arg[0] != '-') {
            if (input) {
                return usage_error("two inputs, '%s' and '%s': 'nutex %s' builds one document", input, arg, name);
            }
            input = arg;
            continue;
        }
        const OptionInfo *option = NULL;
        for (size_t k = 0; k < OPTION_COUNT; ++k) {
            if (!strcmp(OPTIONS[k].name, arg)) {
                option = &OPTIONS[k];
                break;
            }
        }
        if (!option) {
            return usage_error("unknown option '%s' for 'nutex %s' (see 'nutex help %s')", arg, name, name);
        }
        if ((option->commands & bit) == 0) {
            return usage_error("'nutex %s' has no option %s (see 'nutex help %s')", name, arg, name);
        }
        if (given[option->id]) {
            return usage_error("%s is given twice", arg);
        }
        given[option->id] = true;
        if (option->value) {
            if (i + 1 >= count) {
                return usage_error("%s needs a value: %s %s", arg, arg, option->value);
            }
            i += 1;
            values[option->id] = args[i];
        }
    }
    if (!input) {
        return usage_error("'nutex %s' needs an input: nutex %s [options] INPUT.tex", name, name);
    }
    if (given[OPTION_SESSION] && given[OPTION_NO_SESSION]) {
        return usage_error("--session and --no-session contradict each other");
    }
    if (given[OPTION_ETEX] && !given[OPTION_INI]) {
        return usage_error("--etex needs --ini (a document always has e-TeX's extensions)");
    }
    if (given[OPTION_CENSUS] && !given[OPTION_INI]) {
        return usage_error("--census needs --ini");
    }
    if (given[OPTION_DUMP_FORMAT] && !given[OPTION_INI]) {
        return usage_error("--dump-format needs --ini");
    }
    if (given[OPTION_SHELL_ESCAPE] && given[OPTION_OUTPUT_DIR]) {
        return usage_error("--shell-escape with --output-dir is not implemented");
    }
    if (given[OPTION_SHELL_ESCAPE] && given[OPTION_DUMP_FORMAT]) {
        return usage_error("--shell-escape with --dump-format is not implemented (a format is made from the TeX tree alone)");
    }
    if (given[OPTION_FMT] && given[OPTION_INI]) {
        return usage_error("--fmt does not combine with --ini, which loads no format");
    }
    if (given[OPTION_BUILD_TIMEOUT] && !is_milliseconds(values[OPTION_BUILD_TIMEOUT])) {
        return usage_error("--build-timeout wants a whole number of milliseconds above 0, not '%s'", values[OPTION_BUILD_TIMEOUT]);
    }
    if (given[OPTION_OFFLINE]) {
        if (!set_environment("NUTEX_OFFLINE", "1")) {
            return 2;
        }
    }
    if (given[OPTION_BUILD_TIMEOUT]) {
        if (!set_environment("NUTEX_BUILD_TIMEOUT_MS", values[OPTION_BUILD_TIMEOUT])) {
            return 2;
        }
    }
    if (given[OPTION_INTERRUPT_ON_INPUT]) {
        if (!set_environment("NUTEX_INTERRUPT_ON_INPUT", "1")) {
            return 2;
        }
    }
    int session = -1;
    if (given[OPTION_SESSION]) {
        session = 1;
    }
    if (given[OPTION_NO_SESSION]) {
        session = 0;
    }
    bool watch = false;
    bool serve = false;
    switch (command) {
    case COMMAND_BUILD:
        break;
    case COMMAND_WATCH:
        watch = true;
        break;
    case COMMAND_SERVE:
        serve = true;
        break;
    case COMMAND_UPDATE:
    case COMMAND_BIBTEX:
    case COMMAND_BIBER:
    case COMMAND_NUINDEX:
    case COMMAND_MF:
    case COMMAND_HELP:
    case COMMAND_TEXLIVE_VERIFY:
        fprintf(stderr, "NuTeX: internal error: 'nutex %s' is not a build\n", name);
        return 2;
    }
    bool ini = given[OPTION_INI];
    const char *output = values[OPTION_OUTPUT];
    const char *log_path = values[OPTION_LOG];
    const char *jobname = values[OPTION_JOBNAME];
    const char *output_dir = values[OPTION_OUTPUT_DIR];
    /* A document gets its PDF and its transcript beside it, as with pdfLaTeX. An INITEX run (the engine's tests) writes
     * only what it is asked for, and its transcript goes to stdout. */
    char *default_pdf = NULL;
    char *default_log = NULL;
    if (!ini) {
        if (!output) {
            default_pdf = default_output(input, jobname, output_dir, ".pdf");
            output = default_pdf;
        }
        if (!log_path) {
            default_log = default_output(input, jobname, output_dir, ".log");
            log_path = default_log;
        }
    }
    tex_core_options(values[OPTION_FMT], values[OPTION_DUMP_FORMAT], watch, given[OPTION_DRAFT], given[OPTION_SHELL_ESCAPE], session, watch_open,
                     watch_wait);
    int status = tex_core_run(input, log_path, ini, given[OPTION_ETEX], given[OPTION_CENSUS], jobname, output_dir, serve,
                              given[OPTION_STATS], output);
    free(default_pdf);
    free(default_log);
    return status;
}

/* `nutex update`. */
static int update_command(int count, char **args) {
    if (count > 0 && is_help(args[0])) {
        return command_help(COMMAND_UPDATE);
    }
    if (count > 0) {
        return usage_error("'nutex update' takes no arguments, not '%s'", args[0]);
    }
    return texlive_update();
}

/* `nutex bibtex FILE.aux`. */
static int bibtex_command(int count, char **args) {
    const char *aux = NULL;
    for (int i = 0; i < count; ++i) {
        const char *arg = args[i];
        if (is_help(arg)) {
            return command_help(COMMAND_BIBTEX);
        }
        if (arg[0] == '-') {
            return usage_error("unknown option '%s' for 'nutex bibtex' (see 'nutex help bibtex')", arg);
        }
        if (aux) {
            return usage_error("two inputs, '%s' and '%s': 'nutex bibtex' runs on one", aux, arg);
        }
        aux = arg;
    }
    if (!aux) {
        return usage_error("'nutex bibtex' needs an input: nutex bibtex FILE.aux");
    }
    /* BibTeX alone on an .aux file (5.72), as the bibtex program does */
    return bibtex_cli(aux);
}

/* `nutex biber [--output-directory DIR] FILE.bcf`. */
static int biber_command(int count, char **args) {
    const char *bcf = NULL;
    const char *output_dir = NULL;
    for (int i = 0; i < count; ++i) {
        const char *arg = args[i];
        if (is_help(arg)) {
            return command_help(COMMAND_BIBER);
        }
        if (!strcmp(arg, "--output-directory")) {
            if (i + 1 >= count) {
                return usage_error("--output-directory needs a directory (see 'nutex help biber')");
            }
            output_dir = args[i + 1];
            i += 1;
            continue;
        }
        if (arg[0] == '-') {
            return usage_error("unknown option '%s' for 'nutex biber' (see 'nutex help biber')", arg);
        }
        if (bcf) {
            return usage_error("two inputs, '%s' and '%s': 'nutex biber' runs on one", bcf, arg);
        }
        bcf = arg;
    }
    if (!bcf) {
        return usage_error("'nutex biber' needs an input: nutex biber FILE.bcf");
    }
    return biber_cli(bcf, output_dir);
}

/* `nutex nuindex [options] FILE.idx ...`: the options are nuindex's (nuindex.c), and --help. */
static int nuindex_command(int count, char **args) {
    for (int i = 0; i < count; ++i) {
        if (is_help(args[i])) {
            return command_help(COMMAND_NUINDEX);
        }
    }
    return nuindex_cli(count, args);
}

/* `nutex mf [options] -- LINE...`: the options are mf_tool.c's; one before `--` may ask for the help. */
static int mf_command(int count, char **args) {
    for (int i = 0; i < count; ++i) {
        if (!strcmp(args[i], "--")) {
            break;
        }
        if (is_help(args[i])) {
            return command_help(COMMAND_MF);
        }
    }
    return mf_tool_main(count, args);
}

/* `nutex help [COMMAND]`. */
static int help_command(int count, char **args) {
    if (count == 0) {
        return overview();
    }
    if (is_help(args[0])) {
        return command_help(COMMAND_HELP);
    }
    if (count > 1) {
        return usage_error("'nutex help' takes one command, not '%s' and '%s'", args[0], args[1]);
    }
    if (strcmp(args[0], "tools") == 0) {
        return tools_help();
    }
    Command command;
    if (!find_command(args[0], &command)) {
        return usage_error("unknown command '%s' (see 'nutex --help')", args[0]);
    }
    return command_help(command);
}

/* `nutex texlive-verify FILE SIGNATURE`, for the tests of texlive.c; not in the overview. */
static int texlive_verify_command(int count, char **args) {
    if (count > 0 && is_help(args[0])) {
        return command_help(COMMAND_TEXLIVE_VERIFY);
    }
    if (count != 2) {
        return usage_error("'nutex texlive-verify' wants two files: nutex texlive-verify FILE SIGNATURE");
    }
    return texlive_verify_cli(args[0], args[1]);
}

/* Whether `name`, given where a command goes, looks like a document: it ends in .tex, or it is a file. */
static bool looks_like_document(const char *name) {
    size_t length = strlen(name);
    if (length > 4 && !strcmp(name + length - 4, ".tex")) {
        return true;
    }
    struct stat st;
    if (stat(name, &st) == 0 && S_ISREG(st.st_mode)) {
        return true;
    }
    return false;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        return overview();
    }
    const char *first = argv[1];
    if (is_help(first)) {
        return overview();
    }
    if (first[0] == '-') {
        return usage_error("unknown option '%s': options follow a command (see 'nutex --help')", first);
    }
    Command command;
    if (!find_command(first, &command)) {
        if (looks_like_document(first)) {
            return usage_error("unknown command '%s'; to build it: nutex build %s", first, first);
        }
        return usage_error("unknown command '%s' (see 'nutex --help')", first);
    }
    int count = argc - 2;
    char **args = argv + 2;
    switch (command) {
    case COMMAND_BUILD:
        return build_command(command, count, args);
    case COMMAND_WATCH:
        return build_command(command, count, args);
    case COMMAND_SERVE:
        return build_command(command, count, args);
    case COMMAND_UPDATE:
        return update_command(count, args);
    case COMMAND_BIBTEX:
        return bibtex_command(count, args);
    case COMMAND_BIBER:
        return biber_command(count, args);
    case COMMAND_NUINDEX:
        return nuindex_command(count, args);
    case COMMAND_MF:
        return mf_command(count, args);
    case COMMAND_HELP:
        return help_command(count, args);
    case COMMAND_TEXLIVE_VERIFY:
        return texlive_verify_command(count, args);
    }
    return usage_error("unknown command '%s'", first);
}
