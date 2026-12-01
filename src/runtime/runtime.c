/*
 * main() entry point for a stand-alone SBCL image
 */

/*
 * This software is part of the SBCL system. See the README file for
 * more information.
 *
 * This software is derived from the CMUCL system, which was
 * written at Carnegie Mellon University and released into the
 * public domain. The software is in the public domain and is
 * provided with absolutely no warranty. See the COPYING and CREDITS
 * files for more information.
 */

#include "genesis/sbcl.h"

#include <stdio.h>
#include <string.h>
#include <ctype.h>
#ifndef LISP_FEATURE_WIN32
#include <libgen.h>
#endif
#include <sys/types.h>
#ifndef LISP_FEATURE_WIN32
#include <sys/wait.h>
#endif
#include <stdlib.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/param.h>
#include <sys/stat.h>
#ifndef LISP_FEATURE_WIN32
#include <sched.h>
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#endif
#include <errno.h>
#include <locale.h>
#include <limits.h>

#include <time.h>
#include <sys/time.h> // for gettimeofday

#include <signal.h>

#include "runtime.h"
#include "globals.h"
#include "os.h"
#include "interr.h"
#include "interrupt.h"
#include "arch.h"
#include "gc.h"
#include "core.h"
#include "lispregs.h"
#include "thread.h"

#include "genesis/static-symbols.h"
#include "genesis/symbol.h"

struct timespec lisp_init_time;

static char libpath[] = "../lib/sbcl";
char *sbcl_runtime_home;
char *sbcl_runtime;


/*
 * helper functions for dealing with command line args
 */

static char *
copied_existing_filename_or_null(char *filename)
{
    struct stat filename_stat;
    if (stat(filename, &filename_stat)) { /* if failure */
        return 0;
    } else {
        return copied_string(filename);
    }
}

#ifndef LISP_FEATURE_WIN32
static char *
copied_realpath(const char *pathname)
{
    char *messy, *tidy;
    size_t len;

    /* realpath() supposedly can't be counted on to always return
     * an absolute path, so we prepend the cwd to relative paths */
    messy = NULL;
    if (pathname[0] != '/') {
        messy = checked_malloc(PATH_MAX + 1);
        if (getcwd(messy, PATH_MAX + 1) == NULL) {
            free(messy);
            return NULL;
        }
        len = strlen(messy);
        snprintf(messy + len, PATH_MAX + 1 - len, "/%s", pathname);
    }

    tidy = checked_malloc(PATH_MAX + 1);
#ifdef LISP_FEATURE_ANSI_COMPLIANT_LOAD_TRUENAME
    if (realpath((messy ? messy : pathname), tidy) == NULL) {
        if (messy)
            free(messy);
        free(tidy);
        return NULL;
    }
#else
    // I don't know why avoiding realpath shouldn't be the default behavior
    // but I'm sure some user would complain if it were.
    strcpy(tidy, (messy ? messy : pathname));
#endif

    if (messy)
        free(messy);

    return tidy;
}
#endif /* LISP_FEATURE_WIN32 */

/* miscellaneous chattiness */

static void
print_help()
{
    puts(
"Usage: sbcl [runtime-options] [toplevel-options] [user-options]\n\
Common runtime options:\n\
  --help                     Print this message and exit.\n\
  --version                  Print version information and exit.\n\
  --core <filename>          Use the specified core file instead of the default.\n\
  --core-fd <fd>             Read the --core file from this open descriptor.\n\
  --core-offset <n>          With --core-fd, the core starts at this page-aligned\n\
                               byte offset in the file.\n\
  --core-length <n>          With --core-offset, the core's length in bytes.\n\
  --dynamic-space-size <MiB> Size of reserved dynamic space in megabytes.\n\
  --control-stack-size <MiB> Size of reserved control stack in megabytes.\n\
  --tls-limit                Maximum number of thread-local symbols.\n\
\n\
Common toplevel options:\n\
  --sysinit <filename>       System-wide init-file to use instead of default.\n\
  --userinit <filename>      Per-user init-file to use instead of default.\n\
  --no-sysinit               Inhibit processing of any system-wide init-file.\n\
  --no-userinit              Inhibit processing of any per-user init-file.\n\
  --disable-debugger         Invoke sb-ext:disable-debugger.\n\
  --noprint                  Run a Read-Eval Loop without printing results.\n\
  --script [<filename>]      Skip #! line, disable debugger, avoid verbosity.\n\
  --quit                     Exit with code 0 after option processing.\n\
  --non-interactive          Sets both --quit and --disable-debugger.\n\
Common toplevel options that are processed in order:\n\
  --eval <form>              Form to eval when processing this option.\n\
  --load <filename>          File to load when processing this option.\n\
\n\
User options are not processed by SBCL. All runtime options must\n\
appear before toplevel options, and all toplevel options must\n\
appear before user options.\n\
\n\
For more information please refer to the SBCL User Manual, which\n\
should be installed along with SBCL, and is also available from the\n\
website <http://www.sbcl.org/>.\n");
}

static void
print_version()
{
    printf("SBCL %s\n", SBCL_VERSION_STRING);
}

static void
print_banner()
{
    printf(
"This is SBCL %s, an implementation of ANSI Common Lisp.\n\
More information about SBCL is available at <http://www.sbcl.org/>.\n\
\n\
SBCL is free software, provided as is, with absolutely no warranty.\n\
It is mostly in the public domain; some portions are provided under\n\
BSD-style licenses.  See the CREDITS and COPYING files in the\n\
distribution for more information.\n\
", SBCL_VERSION_STRING);
}

/* See SB-MANUAL:@FINDING-PARTS-OF-SBCL. Returns a malloced copy of
 * the core filename. */
static char *
search_for_core ()
{
    char *env_sbcl_home = getenv("SBCL_HOME");
    char *lookhere;
    char *stem = "/sbcl.core";
    char *core = NULL;
    struct stat filename_stat;

    /* Try $SBCL_HOME/sbcl.core */
    if (env_sbcl_home && *env_sbcl_home &&
        !stat(env_sbcl_home, &filename_stat)) {
        lookhere = (char *) calloc(strlen(env_sbcl_home) +
                                   strlen(stem) +
                                   1,
                                   sizeof(char));
        sprintf(lookhere, "%s%s", env_sbcl_home, stem);
        core = copied_existing_filename_or_null(lookhere);
        free(lookhere);
    }

    /* Try <sbcl-bin-dir>/../lib/sbcl/sbcl.core */
    if (!core) {
        lookhere = (char *) calloc(strlen(sbcl_runtime_home) +
                                   strlen(libpath) +
                                   strlen(stem) +
                                   1,
                                   sizeof(char));
        sprintf(lookhere, "%s%s%s", sbcl_runtime_home, libpath, stem);
        core = copied_existing_filename_or_null(lookhere);
        free(lookhere);
    }

    /* Try <sbcl-bin-dir>/sbcl.core */
    if (!core) {
        lookhere = (char *) calloc(strlen(sbcl_runtime_home) +
                                   strlen(stem) +
                                   1,
                                   sizeof(char));
        sprintf(lookhere, "%s%s", sbcl_runtime_home, stem);
        core = copied_existing_filename_or_null(lookhere);
        free(lookhere);
    }

    /* Try ./sbcl.core */
    if (!core) {
        core = copied_existing_filename_or_null("sbcl.core");
    }

    return core;
}

/* Try to find the path to an executable from argv[0], this is only
 * used when os_get_runtime_executable_path() returns NULL */
#ifdef LISP_FEATURE_WIN32
static char *
search_for_executable(const char *argv0)
{
    return NULL;
}
#else /* LISP_FEATURE_WIN32 */
static char *
search_for_executable(const char *argv0)
{
    char *search, *start, *end, *buf;

    /* If argv[0] contains a slash then it's probably an absolute path
     * or relative to the current directory, so check if it exists. */
    if (strchr(argv0, '/') != NULL && access(argv0, F_OK) == 0)
        return copied_realpath(argv0);

    /* Bail on an absolute path which doesn't exist */
    if (argv0[0] == '/')
        return NULL;

    /* Otherwise check if argv[0] exists relative to any directory in PATH */
    search = getenv("PATH");
    if (search == NULL)
        return NULL;
    search = copied_string(search);
    buf = checked_malloc(PATH_MAX + 1);
    for (start = search; (end = strchr(start, ':')) != NULL; start = end + 1) {
        *end = '\0';
        snprintf(buf, PATH_MAX + 1, "%s/%s", start, argv0);
        if (access(buf, F_OK) == 0) {
            free(search);
            search = copied_realpath(buf);
            free(buf);
            return search;
        }
    }
    /* The above for-loop fails to process the last part of PATH if PATH does
     * not end with ':'. We may consider appending an extra ':' to the end of
     * SEARCH.  -- houjingyi 2013-05-24 */
    if (start != NULL && *start != '\0') {
        snprintf(buf, PATH_MAX + 1, "%s/%s", start, argv0);
        if (access(buf, F_OK) == 0) {
            free(search);
            search = copied_realpath(buf);
            free(buf);
            return search;
        }
    }

    free(search);
    free(buf);
    return NULL;
}
#endif /* LISP_FEATURE_WIN32 */

static size_t
parse_size_arg(char *arg, char *arg_name)
{
  char *tail;
  size_t power = 20, res;

  res = strtoul(arg, &tail, 0);

  if (arg == tail) {
    lose("%s argument is not a number: %s", arg_name, arg);
  } else if (tail[0]) {
    if (!strcasecmp("KB", tail) || !strcasecmp("KIB", tail)) {
      power = 10;
    } else if (!strcasecmp("MB", tail) || !strcasecmp("MIB", tail)) {
      power = 20;
    } else if (!strcasecmp("GB", tail) || !strcasecmp("GIB", tail)) {
      power = 30;
    } else if (!strcasecmp("TB", tail) || !strcasecmp("TIB", tail)) {
      power = 40;
    } else {
      lose("%s argument has an unknown suffix: %s", arg_name, tail);
    }
  }
  if ((res <= 0) ||
      (res >= (SIZE_MAX >> power))) {
    lose("%s argument is out of range: %s", arg_name, arg);
  }
  res <<= power;
  return res;
}

static int
parse_core_fd_arg(char *arg)
{
    char *tail;
    long res;

    errno = 0;
    res = strtol(arg, &tail, 10);
    if (arg == tail || tail[0] || errno == ERANGE || res > INT_MAX)
        lose("--core-fd argument is not a descriptor number: %s", arg);
    if (res < 0)
        lose("--core-fd argument is negative: %s", arg);
    return (int)res;
}

static os_vm_offset_t
parse_core_range_arg(char *arg, char *arg_name)
{
    char *tail;
    long long res;

    errno = 0;
    res = strtoll(arg, &tail, 10);
    if (arg == tail || tail[0] || errno == ERANGE)
        lose("%s argument is not a byte count: %s", arg_name, arg);
    if (res < 0)
        lose("%s argument is negative: %s", arg_name, arg);
    return (os_vm_offset_t)res;
}

/* --core supplies the name that Lisp reports for a core read through
 * --core-fd, so the descriptor alone is not enough. A core range names
 * part of the --core-fd file, so it needs the descriptor and both ends. */
static void
check_core_options(bool core_option_seen, os_vm_offset_t core_offset)
{
    if (core_fd >= 0 && !core_option_seen)
        lose("--core-fd requires --core");
    if (core_offset >= 0 && core_length < 0)
        lose("--core-offset requires --core-length");
    if (core_length >= 0 && core_offset < 0)
        lose("--core-length requires --core-offset");
    if (core_offset >= 0 && core_fd < 0)
        lose("--core-offset and --core-length require --core-fd");
}

/* The kernel maps the core's spaces from the --core-fd file, so the range
 * has to start on a page and lie within the file. */
static void
check_core_range(os_vm_offset_t offset)
{
    struct stat info;

    if (offset % os_reported_page_size)
        lose("--core-offset %lld is not a multiple of the page size %d",
             (long long)offset, (int)os_reported_page_size);
    if (fstat(core_fd, &info) < 0)
        lose("could not stat the --core-fd file");
    if (core_length == 0 || core_length > info.st_size
        || offset > info.st_size - core_length)
        lose("--core-offset %lld and --core-length %lld are outside the %lld-byte --core-fd file",
             (long long)offset, (long long)core_length, (long long)info.st_size);
}

#ifdef LISP_FEATURE_WIN32
    wchar_t
#else
    char
#endif
    **posix_argv;

char *core_string;

static void print_environment(int argc, char *argv[], char *envp[])
{
    int n = 0;
    printf("; Commandline arguments:\n");
    while (n < argc) {
        printf(";  %2d: \"%s\"\n", n, argv[n]);
        ++n;
    }
    n = 0;
    printf(";\n; Environment:\n");
    while (envp[n]) {
        printf(";  %2d: \"%s\"\n", n, envp[n]);
        ++n;
    }
}

char * sb_realpath (char *);
char *dir_name(char *path) {
    if (path == NULL)
        return NULL;

    char* result;
    char slashchar =
#ifdef LISP_FEATURE_WIN32
        '\\';
#else
    '/';
#endif

    char *slash = strrchr(path, slashchar);

    if (slash) {
        int prefixlen = slash - path + 1; // keep the slash in the prefix
        result = checked_malloc(prefixlen + 1);
        memcpy(result, path, prefixlen);
        result[prefixlen] = 0;
        return result;
    } else {
        return NULL;
    }
}


struct lisp_startup_options lisp_startup_options;

struct cmdline_options {
    char *core;
#ifdef LISP_FEATURE_WIN32
    wchar_t
#else
    char
#endif
     **argv;
    bool disable_lossage_handler_p;
    int merge_core_pages;
    /* The --core-offset argument, or -1. */
    os_vm_offset_t core_offset;
};

static int is_memsize_arg(char *argv[], int argi, int argc, int *merge_core_pages)
{
    char *arg = argv[argi];
    if (!strcmp(arg, "--dynamic-space-size")) {
        if ((argi+1) >= argc) lose("missing argument for --dynamic-space-size");
        dynamic_space_size = parse_size_arg(argv[argi+1],
                                            "--dynamic-space-size");
        return 2; // return number of elements of argv[] consumed
    }
    if (!strcmp(arg, "--control-stack-size")) {
        if ((argi+1) >= argc) lose("missing argument for --control-stack-size");
        thread_control_stack_size = parse_size_arg(argv[argi+1], "--control-stack-size");
        return 2;
    }
    if (!strcmp(arg, "--tls-limit")) {
        // this is not named "tls-size" because "size" is not the
        // best measurement for how many symbols to allow
        if ((argi+1) >= argc) lose("missing argument for --tls-limit");
        dynamic_values_bytes = bytes_per_tls_symbol * atoi(argv[argi+1]);
        return 2;
    }
    if (!strcmp(arg, "--merge-core-pages")) {
        *merge_core_pages = 1;
        return 1;
    }
    if (!strcmp(arg, "--no-merge-core-pages")) {
        *merge_core_pages = 0;
        return 1;
    }
    return 0;
}

static struct cmdline_options
parse_argv(struct memsize_options memsize_options,
           int argc, char *argv[], char *envp[], char *core)
{
#ifdef LISP_FEATURE_WIN32
    wchar_t
#else
        char
#endif
        **sbcl_argv = 0;
    /* other command line options */
    bool disable_lossage_handler_p
#if defined(LISP_FEATURE_SB_LDB)
        = 0;
#else
        = 1;
#endif
    bool debug_environment_p = 0;
    int merge_core_pages = -1;
    os_vm_offset_t core_offset = -1;

    int argi = 1;
    int n_consumed;
    if (memsize_options.present_in_core) {
        /* Our arg parsing isn't (and can't be) integrated with the application's,
         * but we really want users to be able to override the heap size.
         * So don't parse most options, but _do_ parse memory size options and/or
         * core page merging options, wherever they occur, and strip them out.
         * Any args that remain are passed through to Lisp.
         *
         * This does have a small semantic glitch: If your executable accepts
         * flags such as "--my-opt" "--merge-core-pages" where "--merge-core-pages"
         * is literally (and perversely) the value the user gives to "--my-opt",
         * that's just too bad! The somewhat conventional "--" option will stop
         * parsing SBCL options and pass everything else through including the "--".
         * The rationale for passing "--" through is that we're trying to be
         * as uninvasive as possible. Let's hope that nobody needs to put a "--"
         * to the left of any of the memory size options */
        dynamic_space_size = memsize_options.dynamic_space_size;
        thread_control_stack_size = memsize_options.thread_control_stack_size;
        dynamic_values_bytes = memsize_options.thread_tls_bytes;
        if (memsize_options.present_in_core == 2) {
            int stop_parsing = 0; // have we seen '--'
            int output_index = 1;
#ifndef LISP_FEATURE_WIN32
            sbcl_argv = checked_malloc((argc + 1) * sizeof(char *));
            char **argv_source = argv;
#else
            int wargc;
            wchar_t **argv_source;
            argv_source = CommandLineToArgvW(GetCommandLineW(), &wargc);
            sbcl_argv = checked_malloc((wargc + 1) * sizeof(wchar_t *));
#endif
            sbcl_argv[0] = argv_source[0];

            while (argi < argc) {
                if (stop_parsing) // just copy it over
                    sbcl_argv[output_index++] = argv_source[argi++];
                else if (!strcmp(argv[argi], "--")) // keep it, but parse nothing else
                    sbcl_argv[output_index++] = argv_source[argi++], stop_parsing = 1;
                else if ((n_consumed = is_memsize_arg(argv, argi, argc, &merge_core_pages)))
                    argi += n_consumed; // eat it
                else // default action - copy it
                    sbcl_argv[output_index++] = argv_source[argi++];
            }
            sbcl_argv[output_index] = 0;
        } else {
#ifndef LISP_FEATURE_WIN32
            sbcl_argv = argv;
#else
            int wargc;
            sbcl_argv = CommandLineToArgvW(GetCommandLineW(), &wargc);
#endif
        }
    } else {
        bool end_runtime_options = 0;
        bool core_option_seen = 0;
        /* Parse our any of the command-line options that we handle from C,
         * stopping at the first one that we don't, and leave the rest */
        while (argi < argc) {
            char *arg = argv[argi];
            if (0 == strcmp(arg, "--script")) {
                /* This is both a runtime and a toplevel option. As a
                 * runtime option, it is equivalent to --noinform.
                 * This exits, and does not increment argi, so that
                 * TOPLEVEL-INIT sees the option. */
                lisp_startup_options.noinform = 1;
                end_runtime_options = 1;
                disable_lossage_handler_p = 1;
                lose_on_corruption_p = 1;
                break;
            } else if (0 == strcmp(arg, "--noinform")) {
                lisp_startup_options.noinform = 1;
                ++argi;
            } else if (0 == strcmp(arg, "--core")) {
                if (core) {
                    lose("more than one core file specified");
                } else {
                    ++argi;
                    if (argi >= argc) {
                        lose("missing filename for --core argument");
                    }
                    core = copied_string(argv[argi]);
                    core_option_seen = 1;
                    ++argi;
                }
            } else if (0 == strcmp(arg, "--core-fd")) {
                if (core_fd >= 0)
                    lose("more than one --core-fd specified");
                ++argi;
                if (argi >= argc)
                    lose("missing descriptor for --core-fd argument");
                core_fd = parse_core_fd_arg(argv[argi]);
                ++argi;
            } else if (0 == strcmp(arg, "--core-offset")) {
                if (core_offset >= 0)
                    lose("more than one --core-offset specified");
                ++argi;
                if (argi >= argc)
                    lose("missing byte offset for --core-offset argument");
                core_offset = parse_core_range_arg(argv[argi], "--core-offset");
                ++argi;
            } else if (0 == strcmp(arg, "--core-length")) {
                if (core_length >= 0)
                    lose("more than one --core-length specified");
                ++argi;
                if (argi >= argc)
                    lose("missing byte count for --core-length argument");
                core_length = parse_core_range_arg(argv[argi], "--core-length");
                ++argi;
            } else if (0 == strcmp(arg, "--help")) {
                /* I think this is the (or a) usual convention: upon
                 * seeing "--help" we immediately print our help
                 * string and exit, ignoring everything else. */
                check_core_options(core_option_seen, core_offset);
                print_help();
                exit(0);
            } else if (0 == strcmp(arg, "--version")) {
                /* As in "--help" case, I think this is expected. */
                check_core_options(core_option_seen, core_offset);
                print_version();
                exit(0);
            } else if ((n_consumed = is_memsize_arg(argv, argi, argc, &merge_core_pages))) {
                argi += n_consumed;
            } else if (0 == strcmp(arg, "--debug-environment")) {
                debug_environment_p = 1;
                ++argi;
            } else if (0 == strcmp(arg, "--disable-ldb")) {
                disable_lossage_handler_p = 1;
                ++argi;
            } else if (0 == strcmp(arg, "--lose-on-corruption")) {
                lose_on_corruption_p = 1;
                ++argi;
            } else if (0 == strcmp(arg, "--end-runtime-options")) {
                end_runtime_options = 1;
                ++argi;
                break;
            } else {
                /* This option was unrecognized as a runtime option,
                 * so it must be a toplevel option or a user option,
                 * so we must be past the end of the runtime option
                 * section. */
                break;
            }
        }
        check_core_options(core_option_seen, core_offset);
        /* This is where we strip out those options that we handle. We
         * also take this opportunity to make sure that we don't find
         * an out-of-place "--end-runtime-options" option. */
        {
            char *argi0 = argv[argi];
            int argj = 1;
#ifndef LISP_FEATURE_WIN32
            /* (argc - argi) for the arguments, one for the binary,
               and one for the terminating NULL. */
            sbcl_argv = checked_malloc((2 + argc - argi) * sizeof(char *));
            sbcl_argv[0] = argv[0];
            while (argi < argc) {
                char *arg = argv[argi++];
                /* If we encounter --end-runtime-options for the first
                 * time after the point where we had to give up on
                 * runtime options, then the point where we had to
                 * give up on runtime options must've been a user
                 * error. */
                if (!end_runtime_options &&
                    0 == strcmp(arg, "--end-runtime-options")) {
                    lose("bad runtime option \"%s\"", argi0);
                }
                sbcl_argv[argj++] = arg;
            }
#else
            /* The runtime options are processed as chars above, which may
             * not always work but may be good enough for now, as it
             * has been for a long time. */
            int wargc;
            wchar_t** wargv;
            wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
            sbcl_argv = checked_malloc((((argi < wargc) ? (wargc - argi) : 0) + 2)
                                          * sizeof(wchar_t *));
            sbcl_argv[0] = wargv[0];
            while (argi < wargc) {
                wchar_t *warg = wargv[argi++];
                if (!end_runtime_options &&
                    0 == wcscmp(warg, L"--end-runtime-options")) {
                    lose("bad runtime option \"%s\"", argi0);
                }
                sbcl_argv[argj++] = warg;
            }
#endif
            sbcl_argv[argj] = 0;
        }
    }
    if (debug_environment_p) {
        print_environment(argc, argv, envp);
    }

    struct cmdline_options o;
    o.core = core;
    o.argv = sbcl_argv;
    o.disable_lossage_handler_p = disable_lossage_handler_p;
    o.merge_core_pages = merge_core_pages;
    o.core_offset = core_offset;
    return o;
}

void dyndebug_init(void);

static int
initialize_lisp_runtime(int argc, char *argv[], char *envp[],
                        bool retain_main_thread)
{
#ifdef LISP_FEATURE_WIN32
    /* Exception handling support structure. Evil Win32 hack. */
    struct lisp_exception_frame exception_frame;
#endif
#ifdef LISP_FEATURE_UNIX
#ifdef LISP_FEATURE_OS_PROVIDES_CLOCK_GETTIME
    clock_gettime(
#ifdef LISP_FEATURE_LINUX
        CLOCK_MONOTONIC_COARSE
#else
        CLOCK_MONOTONIC
#endif
        , &lisp_init_time);
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    lisp_init_time.tv_sec = tv.tv_sec;
    lisp_init_time.tv_nsec = tv.tv_usec * 1000;
#endif
#endif

    /* the name of the core file we're to execute. Note that this is
     * a malloc'ed string which should be freed eventually. */
    char *core = 0;

    os_vm_offset_t embedded_core_offset = 0;

    struct memsize_options memsize_options;
    memsize_options.present_in_core = 0;
    extern void sb_query_os_page_size();
    sb_query_os_page_size();

    bool have_hardwired_spaces = os_preinit(argv, envp);

    interrupt_init();
#ifdef LISP_FEATURE_UNIX
    /* Use SETMASK instead of BLOCK to clear the inhereted sigmask. */
    thread_sigmask(SIG_SETMASK, &blockable_sigset, 0);
#endif

    /* Check early to see if this executable has an embedded core,
     * which also populates runtime_options if the core has runtime
     * options */
    sbcl_runtime = os_get_runtime_executable_path();
    if (sbcl_runtime) {
        os_vm_offset_t offset = search_for_embedded_core(sbcl_runtime, &memsize_options);
        if (offset != -1) {
            core = sbcl_runtime;
            embedded_core_offset = offset;
        }
    }

    if (!core) {
        char *exe_path = search_for_executable(argv[0]);
        if (exe_path && !(sbcl_runtime && strcmp(sbcl_runtime, exe_path) == 0)) {
            os_vm_offset_t offset = search_for_embedded_core(exe_path, &memsize_options);
            if (offset != -1) {
                free(core);
                sbcl_runtime = exe_path;
                core = exe_path;
                embedded_core_offset = offset;
            } else {
                if (!sbcl_runtime)
                    sbcl_runtime = exe_path;
                else
                    free(exe_path);
            }
        } else {
            free(exe_path);
        }
    }

    sbcl_runtime_home = dir_name(argv[0]);
    if (!sbcl_runtime_home) {
        sbcl_runtime_home = dir_name(sbcl_runtime);
        if (!sbcl_runtime_home)
            sbcl_runtime_home = libpath;
    }

    struct cmdline_options options = parse_argv(memsize_options, argc, argv, envp, core);

    /* Align down to multiple of page_table page size, and to the appropriate
     * stack alignment. */
    dynamic_space_size &= ~(sword_t)(BACKEND_PAGE_BYTES-1);
#ifdef LISP_FEATURE_GENERATIONAL
    dynamic_space_size &= ~(sword_t)(GENCGC_PAGE_BYTES-1);
#endif
    thread_control_stack_size &= ~(sword_t)(CONTROL_STACK_ALIGNMENT_BYTES-1);

    os_init();
    dyndebug_init();
    // FIXME: if the 'have' flag is 0 and you've disabled disabling of ASLR
    // then we haven't done an exec(), nor unmapped the mappings that were obtained
    // already obtained (if any) so it is unhelpful to try again here.
    if (!have_hardwired_spaces) allocate_hardwired_spaces(1);
    gc_init();

    /* If no core file was specified, look for one. */
    core = options.core;
    if (!core && !(core = search_for_core())) {
      /* Try resolving symlinks */
      if (sbcl_runtime) {
        if (sbcl_runtime_home != libpath)
            free(sbcl_runtime_home);
        char* real = sb_realpath(sbcl_runtime);
        if (!real)
          goto lose;
        sbcl_runtime_home = dir_name(real);
        free(real);
        if (!sbcl_runtime_home)
          goto lose;
        if(!(core = search_for_core()))
          goto lose;
      } else {
      lose:
        lose("Can't find sbcl.core");
      }
    }

    if (embedded_core_offset)
        lisp_startup_options.noinform = 1;

    if (!lisp_startup_options.noinform) {
        print_banner();
        fflush(stdout);
    }

    if (options.core_offset >= 0) {
        /* The host named the core's range in the --core-fd file, which
         * need not end with an embedded-core trailer. As with a found
         * trailer, the range doesn't change the decisions made above. */
        check_core_range(options.core_offset);
        embedded_core_offset = options.core_offset;
    } else if (embedded_core_offset == 0) {
        /* Here we make a last attempt at recognizing an embedded core,
         * so that a file with an embedded core is a valid argument to
         * --core.  We take care that any decisions on special behaviour
         * (suppressed banner, embedded options) have already been made
         * before we reach this block, so that there is no observable
         * difference between "embedded" and "bare" images given to
         * --core. */
        os_vm_offset_t offset = search_core_file_for_embedded_core(core);
        if (offset != -1)
            embedded_core_offset = offset;
    }

    globals_init();

    /* Doing this immediately after the core has been located
     * and before any random malloc() calls occur improves the chance
     * of mapping dynamic space at our preferred address (if movable).
     * If not movable, it was already mapped in allocate_spaces(). */
    struct initfunctions initfun
        = load_core_file(core, embedded_core_offset, options.merge_core_pages);
    if (!initfun.lispfun) lose("couldn't find initial function");
    core_fd = -1; // loading is done, and the host may close it once we return
    core_length = -1;

#if defined(SVR4) || defined(__linux__) || defined(__NetBSD__) || defined(__HAIKU__)
    tzset();
#endif

    if (!options.disable_lossage_handler_p)
        enable_lossage_handler();

#ifdef LISP_FEATURE_OS_PROVIDES_DLOPEN
    // Address of undefined_alien is unimportant so leave it until last to allocate
    undefined_alien_address =
        os_alloc_gc_space(0, MOVABLE|IS_GUARD_PAGE, NULL, os_reported_page_size);
    if (!undefined_alien_address) lose("could not allocate guard page for undefined alien");
#endif
    os_link_runtime(initfun.c_linkage_vector, initfun.c_linkage_count);

#ifdef LISP_FEATURE_IMMOBILE_SPACE
    /* Delayed until after dynamic space has been mapped, fixups made,
     * and/or immobile-space linkage entries written,
     * since it was too soon earlier to handle write faults. */
    write_protect_immobile_space();
#endif

    /* Requires STATIC_SPACE_START to have been calculated. */
#if defined(LISP_FEATURE_SB_SAFEPOINT)
    extern void safepoint_init(void);
    safepoint_init();
#endif

    arch_install_interrupt_handlers();
#ifndef LISP_FEATURE_WIN32
    os_install_interrupt_handlers();
# ifdef LISP_FEATURE_SB_SAFEPOINT
    ll_install_handler(SIGURG, thruption_handler);
# elif defined LISP_FEATURE_SB_THREAD
    ll_install_handler(SIG_STOP_FOR_GC, sig_stop_for_gc_handler);
# endif
#else
/*     wos_install_interrupt_handlers(handler); */
    wos_install_interrupt_handlers(&exception_frame);
#endif

    /* Pass core filename and the processed argv into Lisp. They'll
     * need to be processed further there, to do locale conversion.
     */
    core_string = core;
    posix_argv = options.argv;

    create_main_lisp_thread(initfun.lispfun, retain_main_thread);
    return 0;
}

int
initialize_lisp(int argc, char *argv[], char *envp[])
{
    return initialize_lisp_runtime(argc, argv, envp, false);
}

#if defined(LISP_FEATURE_SB_LINKABLE_RUNTIME) && defined(LISP_FEATURE_ARM64) \
    && defined(LISP_FEATURE_DARWIN)
/* The host calls once on its main thread with a returning saved core. The
 * runtime and the initial Lisp thread stay attached for the process lifetime. */
int
initialize_lisp_host(int argc, char *argv[], char *envp[])
{
    return initialize_lisp_runtime(argc, argv, envp, true);
}
#endif

int lisp_gc_strategy_id() { return GC_STRATEGY_ID; }

/**
 * Convert UTF-8 to UCS4 assuming adequate output space and well-formed input.
 *  input -  pointer to UTF-8 octets
 *  in_len - number of octets to process
 *  output - VECTOR-SAP of the resulting Lisp SIMPLE-CHARACTER-STRING
 * Returns the number of UCS4 characters placed into 'output'
 */
size_t utf8_into_simple_character_string(const uint8_t* input, size_t in_len, uint32_t* output)
{
    const uint8_t* in = input;
    const uint8_t* end = input + in_len;
    uint32_t* out_start = output;

    while (in < end) {
        uint8_t first = *in++;
        uint32_t c; // codepoint
        if (first < 0x80) { // 1-byte sequence (0xxxxxxx)
            c = first;
        } else if (first < 0xE0) { // 2-byte sequence (110xxxxx 10xxxxxx)
            c = ((first & 0x1F) << 6) | (in[0] & 0x3F);
            in += 1;
        } else if (first < 0xF0) { // 3-byte sequence (1110xxxx 10xxxxxx 10xxxxxx)
            c = ((first & 0x0F) << 12) | ((in[0] & 0x3F) << 6) | (in[1] & 0x3F);
            in += 2;
        } else { // 4-byte sequence (11110xxx 10xxxxxx 10xxxxxx 10xxxxxx)
            c = ((first & 0x07) << 18) | ((in[0] & 0x3F) << 12)
              | ((in[1] & 0x3F) << 6) | (in[2] & 0x3F);
            in += 3;
        }
        *output++ = c;
    }
    return output - out_start;
}
