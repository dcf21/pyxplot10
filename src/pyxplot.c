// pyxplot.c
//
// The code in this file is part of Pyxplot
// <http://www.pyxplot.org.uk>
//
// Copyright (C) 2006-2027 Dominic Ford <coders@pyxplot.org.uk>
//               2008-2013 Ross Church
//
// $Id$
//
// Pyxplot is free software; you can redistribute it and/or modify it under the
// terms of the GNU General Public License as published by the Free Software
// Foundation; either version 2 of the License, or (at your option) any later
// version.
//
// You should have received a copy of the GNU General Public License along with
// Pyxplot; if not, write to the Free Software Foundation, Inc., 51 Franklin
// Street, Fifth Floor, Boston, MA  02110-1301, USA

// ----------------------------------------------------------------------------

// The entry point of Pyxplot. main() initialises the context, settings, parser and memory allocator, reads the
// configuration file and command-line switches, starts the child support process (children.c), which creates a private
// temporary directory and runs the viewers and other helpers, and then runs each script named on the command line, or
// an interactive session. On exit, or on SIGINT, it saves the readline history and frees everything.

#define _PYXPLOT_C 1

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <setjmp.h>
#include <time.h>
#include <sys/stat.h>

#ifdef HAVE_READLINE
#include <readline/readline.h>
#include <readline/history.h>
#endif

#include <gsl/gsl_errno.h>

#include "stringTools/asciidouble.h"
#include "stringTools/strConstants.h"

#include "coreUtils/list.h"
#include "coreUtils/dict.h"
#include "coreUtils/memAlloc.h"
#include "coreUtils/errorReport.h"
#include "epsMaker/kpse_wrap.h"

#include "canvasItems.h"
#include "children.h"
#include "input.h"
#include "pplConstants.h"
#include "settings/papersizes.h"
#include "settings/settings_fns.h"
#include "settings/settingTypes.h"
#include "settings/textConstants.h"
#include "settings/withWords_fns.h"

#include "parser/parser.h"

#include "userspace/context.h"
#include "userspace/pplObj_fns.h"

#include "pyxplot.h"
#include "readConf.h"

// SIGINT Handling information

sigjmp_buf ppl_sigjmpToMain;
sigjmp_buf *ppl_sigjmpFromSigInt = NULL;

//! main - Entry point for Pyxplot. Initialises the context, settings and child support process, then runs each of the
//! scripts named on the command line, or an interactive session if none are given.
//! \param [in] argc - The number of command-line arguments
//! \param [in] argv - The command-line arguments
//! \return The exit status of the process: 1 if any errors were reported in script files or piped input, else 0

int main(const int argc, char **argv) {
    // Variables for setting up the session and its temporary directory
    char msg[PPL_MSG_LENGTH];
    int i, fail = 0, exitStatus;
    int tempdirnumber = 1;
    char tempdirpath[FNAME_LENGTH];
    const char *EnvDisplay;
    struct stat statinfo;

    // Signals to unblock when exiting after SIGINT, and the wait used while the temporary directory is created
    sigset_t sigs;

    struct timespec waitperiod, waitedperiod; // A time.h timespec specifier for a 50ms nanosleep wait
    waitperiod.tv_sec = 0;
    waitperiod.tv_nsec = 50000000;

    // Initialise sub-modules
    ppl_PaperSizeInit();
    ppl_context *context = ppl_contextInit();
    setenv("TZ", "UTC", 1);
    if (DEBUG) ppl_log(&context->errcontext, "Initialising Pyxplot.");
    // Log the timezone in debugging mode
    if (DEBUG) {
        ppl_snprintfTrunc(msg, sizeof(msg), "Detected timezone <%s>.", context->set->term_default.timezone);
        ppl_log(&context->errcontext, msg);
    }
    ppl_memAlloc_MemoryInit(&context->errcontext, &ppl_error, &ppl_log);
    if (!ppl_inputInit(context)) ppl_fatal(&context->errcontext, __FILE__, __LINE__, "Out of memory.");
    ppltxt_init();

    // Turn off GSL's automatic error handler
    gsl_set_error_handler_off();

    // Initialise GNU Readline
#ifdef HAVE_READLINE
    ppl_parseAutocompleteSetContext(
            context); // Tab completer needs to be able to access root-level context, even though rl doesn't pass it
    rl_readline_name = "Pyxplot"; // Allow conditional parsing of the ~/.inputrc file.
    rl_attempted_completion_function = ppl_rl_completion; // Tell the completer that we want a crack first.
#endif

    // Set up command-line parser; do this BEFORE reading config files, which may contain a [script] section which needs parsing
    if (DEBUG) ppl_log(&context->errcontext, "Setting up command-line parser from RE++ definitions.");
    ppl_parserInit(context);

    // Set default terminal
    EnvDisplay = getenv("DISPLAY"); // Check whether the environment variable DISPLAY is set
    if (strcmp(GHOSTVIEW_COMMAND, "/bin/false") != 0)
        context->set->term_current.viewer = context->set->term_default.viewer = SW_VIEWER_GV;
    else if (strcmp(GGV_COMMAND, "/bin/false") != 0)
        context->set->term_current.viewer = context->set->term_default.viewer = SW_VIEWER_GGV;
    else context->set->term_current.viewer = context->set->term_default.viewer = SW_VIEWER_NULL;

    // Initialise settings and read configuration file; do this BEFORE processing command-line arguments which take precedence
    if (DEBUG) ppl_log(&context->errcontext, "Reading configuration file.");
    ppl_readconfig(context);

    // Scan command-line options for any switches
    for (i = 1; i < argc; i++) {
        if (strlen(argv[i]) == 0) continue;
        // Words not starting with a dash are scripts to run, so the session is not interactive unless - is also given
        if (argv[i][0] != '-') {
            if (context->willBeInteractive == 1) context->willBeInteractive = 0;
            continue;
        }
        if (strcmp(argv[i], "-q") == 0) context->errcontext.session_default.splash = SW_ONOFF_OFF;
        else if (strcmp(argv[i], "-quiet") == 0) context->errcontext.session_default.splash = SW_ONOFF_OFF;
        else if (strcmp(argv[i], "--quiet") == 0) context->errcontext.session_default.splash = SW_ONOFF_OFF;
        else if (strcmp(argv[i], "-V") == 0) context->errcontext.session_default.splash = SW_ONOFF_ON;
        else if (strcmp(argv[i], "-verbose") == 0) context->errcontext.session_default.splash = SW_ONOFF_ON;
        else if (strcmp(argv[i], "--verbose") == 0) context->errcontext.session_default.splash = SW_ONOFF_ON;
        else if (strcmp(argv[i], "-c") == 0) context->errcontext.session_default.color = SW_ONOFF_ON;
        else if (strcmp(argv[i], "-colour") == 0) context->errcontext.session_default.color = SW_ONOFF_ON;
        else if (strcmp(argv[i], "--colour") == 0) context->errcontext.session_default.color = SW_ONOFF_ON;
        else if (strcmp(argv[i], "-color") == 0) context->errcontext.session_default.color = SW_ONOFF_ON;
        else if (strcmp(argv[i], "--color") == 0) context->errcontext.session_default.color = SW_ONOFF_ON;
        else if (strcmp(argv[i], "-m") == 0) context->errcontext.session_default.color = SW_ONOFF_OFF;
        else if (strcmp(argv[i], "-mono") == 0) context->errcontext.session_default.color = SW_ONOFF_OFF;
        else if (strcmp(argv[i], "--mono") == 0) context->errcontext.session_default.color = SW_ONOFF_OFF;
        else if (strcmp(argv[i], "-monochrome") == 0) context->errcontext.session_default.color = SW_ONOFF_OFF;
        else if (strcmp(argv[i], "--monochrome") == 0) context->errcontext.session_default.color = SW_ONOFF_OFF;
        else if (strcmp(argv[i], "-") == 0) context->willBeInteractive = 2;
        else if ((strcmp(argv[i], "-v") == 0) || (strcmp(argv[i], "-version") == 0) ||
                 (strcmp(argv[i], "--version") == 0)) {
            printf("%s\n", ppltxt_version);
            if (DEBUG) ppl_log(&context->errcontext, "Reported version number as requested.");
            ppl_memAlloc_FreeAll(0);
            ppl_memAlloc_MemoryStop();
            return 0;
        } else if ((strcmp(argv[i], "-h") == 0) || (strcmp(argv[i], "-help") == 0) ||
                   (strcmp(argv[i], "--help") == 0)) {
            printf("%s\n", ppltxt_help);
            if (DEBUG) ppl_log(&context->errcontext, "Reported help text as requested.");
            ppl_memAlloc_FreeAll(0);
            ppl_memAlloc_MemoryStop();
            return 0;
        } else {
            ppl_snprintfTrunc(
                    msg, sizeof(msg),
                    "Received switch '%s' which was not recognised. Type 'pyxplot -help' for a list of available command-line options.",
                    argv[i]);
            ppl_error(&context->errcontext, ERR_PREFORMED, -1, -1, msg);
            if (DEBUG) ppl_log(&context->errcontext, "Received unexpected command-line switch.");
            ppl_memAlloc_FreeAll(0);
            ppl_memAlloc_MemoryStop();
            return 1;
        }
    }

    // Revert default terminal to postscript if we can't access display
    if (!context->termtypeSetInConfigfile) {
        if ((EnvDisplay == NULL) || (EnvDisplay[0] == '\0') || (context->set->term_default.viewer == SW_VIEWER_NULL) ||
            (isatty(STDIN_FILENO) != 1)) {
            if (DEBUG)
                ppl_log(&context->errcontext,
                        "Detected that we are running a non-interactive session; defaulting to the EPS terminal.");
            context->set->term_current.TermType = context->set->term_default.TermType = SW_TERMTYPE_EPS;
        } else if (!context->willBeInteractive) {
            if (DEBUG)
                ppl_log(&context->errcontext,
                        "Detected that we are running a non-interactive session; defaulting to the X11_persist terminal.");
            context->set->term_current.TermType = context->set->term_default.TermType = SW_TERMTYPE_X11P;
        }
    }

    // Decide upon a path for a temporary directory for us to live in
    if (DEBUG) ppl_log(&context->errcontext, "Finding a filepath for a temporary directory.");
    if (getcwd(context->errcontext.session_default.cwd, FNAME_LENGTH) == NULL) {
        ppl_fatal(&context->errcontext, __FILE__, __LINE__, "Could not read current working directory.");
    } // Store cwd
    // Find a temporary directory name which is not in use
    while (1) {
        ppl_snprintfTrunc(tempdirpath, sizeof(tempdirpath), "/tmp/pyxplot_%d_%d", getpid(), tempdirnumber);
        if (access(tempdirpath, F_OK) != 0) break;
        tempdirnumber++;
    } // Find an unused dir path
    ppl_snprintfTrunc(context->errcontext.session_default.tempdir, sizeof(context->errcontext.session_default.tempdir),
                      "%s", tempdirpath); // Store our chosen temporary directory path

    // Launch child process
    if (DEBUG) ppl_log(&context->errcontext, "Launching the Child Support Process.");
    pplcsp_init(context);

    // Set program name within kpathsea
    ppl_kpse_wrap_init(context);

    // Set up SIGINT handler
    if (sigsetjmp(ppl_sigjmpToMain, 1) == 0) {
        ppl_sigjmpFromSigInt = &ppl_sigjmpToMain;
        if (signal(SIGINT, SIG_IGN) != SIG_IGN) signal(SIGINT, ppl_sigIntHandle);
        signal(SIGPIPE, SIG_IGN);

        // Wait for temporary directory to appear, and change directory into it
        if (DEBUG) ppl_log(&context->errcontext, "Waiting for temporary directory to appear.");
        ppl_snprintfTrunc(tempdirpath, sizeof(tempdirpath), "%s", context->errcontext.session_default.tempdir);
        // Wait for up to five seconds for the child process to create the temporary directory
        for (i = 0; i < 100; i++) {
            if (access(tempdirpath, F_OK) == 0) break;
            nanosleep(&waitperiod, &waitedperiod);
        } // Wait for temp dir to be created by child process
        if (access(tempdirpath, F_OK) != 0) {
            fail = 1;
        } // If it never turns up, fail.
        // The directory must be a directory owned by this user
        else {
            stat(tempdirpath, &statinfo); // Otherwise stat it and make sure it's a directory we own
            if (!S_ISDIR(statinfo.st_mode)) fail = 1;
            if (statinfo.st_uid != getuid()) fail = 1;
        }
        if (fail == 1) { ppl_fatal(&context->errcontext, __FILE__, __LINE__, "Failed to create temporary directory."); }

        // Read GNU Readline history
#ifdef HAVE_READLINE
        if (DEBUG) ppl_log(&context->errcontext, "Reading GNU Readline history.");
        if (snprintf(tempdirpath, FNAME_LENGTH, "%s%s%s", context->errcontext.session_default.homedir, PATHLINK,
                     ".pyxplot_history") < FNAME_LENGTH)
            read_history(tempdirpath);
        stifle_history(1000);
#endif

        // Scan command line and process all script files we have been given
        for (i = 1; i < argc; i++) {
            if (strlen(argv[i]) == 0) continue;
            // A dash on its own means an interactive session at that point; any other switch has already been handled
            if (argv[i][0] == '-') {
                if (argv[i][1] == '\0') ppl_interactiveSession(context);
                continue;
            }
            ppl_processScript(context, argv[i], 0);
        }
        if (context->willBeInteractive == 1) ppl_interactiveSession(context);

        // SIGINT longjmps to main return here
    } else {
        sigemptyset(&sigs);
        sigaddset(&sigs, SIGCHLD);
        sigprocmask(SIG_UNBLOCK, &sigs, NULL);
        ppl_error(&context->errcontext, ERR_PREFORMED, -1, -1, "\nReceived SIGINT. Terminating.");
    }

    // Notify the CSP that we are about to quit
    pplcsp_sendCommand(context, "B\n");

    // Free all of the plot styles which are set
    for (i = 0; i < MAX_PLOTSTYLES; i++) ppl_withWordsDestroy(context, &(context->set->plot_styles[i]));
    for (i = 0; i < MAX_PLOTSTYLES; i++) ppl_withWordsDestroy(context, &(context->set->plot_styles_default[i]));

    // Save GNU Readline history
#ifdef HAVE_READLINE
    // Save the readline history of interactive sessions
    if ((context->willBeInteractive > 0) && (isatty(STDIN_FILENO) == 1)) {
        if (DEBUG) ppl_log(&context->errcontext, "Saving GNU Readline history.");
        if (snprintf(tempdirpath, FNAME_LENGTH, "%s%s%s", context->errcontext.session_default.homedir, PATHLINK,
                     ".pyxplot_history") < FNAME_LENGTH)
            write_history(tempdirpath);
    }
#endif

    // Terminate
    ppl_directive_clear(context, NULL, NULL, 0);
    if (signal(SIGCHLD, SIG_DFL) == SIG_ERR)
        ppl_fatal(&context->errcontext, __FILE__, __LINE__,
                  "Main process could not unconfigure signal handler for SIGCHLD.");
    ppl_memAlloc_FreeAll(0);
    ppl_memAlloc_MemoryStop();
    if (DEBUG) ppl_log(&context->errcontext, "Terminating normally.");
    exitStatus = (context->errcontext.errorCount > 0) ? 1 : 0; // Exit with status 1 if any errors were reported
    ppl_contextFree(context);
    return exitStatus;
}

//! ppl_sigIntHandle - SIGINT handler used while Pyxplot is starting up, which jumps back to main(). A second SIGINT
//! terminates the process.
//! \param [in] signo - The signal number

void ppl_sigIntHandle(const int signo) {
    sigjmp_buf *destination = ppl_sigjmpFromSigInt;
    ppl_sigjmpFromSigInt =
            NULL; // DO NOT recursively go back to the same sigint handler over and over again if it doesn't seem to work.
    if (destination != NULL) siglongjmp(*destination, 1);
    raise(SIGTERM);
    raise(SIGKILL);
}
