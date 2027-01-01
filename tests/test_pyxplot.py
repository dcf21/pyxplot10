#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# test_pyxplot.py
#
# The code in this file is part of Pyxplot
# <http://www.pyxplot.org.uk>
#
# Copyright (C) 2006-2027 Dominic Ford <coders@pyxplot.org.uk>
#               2008-2013 Ross Church
#
# $Id$
#
# Pyxplot is free software; you can redistribute it and/or modify it under the
# terms of the GNU General Public License as published by the Free Software
# Foundation; either version 3 of the License, or (at your option) any later
# version.
#
# You should have received a copy of the GNU General Public License along with
# Pyxplot; if not, write to the Free Software Foundation, Inc., 51 Franklin
# Street, Fifth Floor, Boston, MA  02110-1301, USA

# ----------------------------------------------------------------------------

"""
Pyxplot's automated tests, run with Python's unittest framework:

    python3 tests/test_pyxplot.py                 # Run all tests
    python3 tests/test_pyxplot.py -k units        # Run tests whose names contain "units"
    python3 -m unittest discover -s tests         # Equivalent, using unittest's test discovery

Each test is a Pyxplot script tests/<suite>/<name>.ppl, which becomes the test method test_<name> of the TestCase
class Test<Suite>. The script is run in a fresh temporary directory, and passes if Pyxplot's output and exit status
are as expected:

* <name>.out holds the expected stdout. If it does not exist, the script must write nothing to stdout.
* <name>.err holds the expected stderr. If it does not exist, the script must write nothing to stderr.
* Pyxplot must exit with status 1 if <name>.err exists (since it reports errors), and with status 0 otherwise.

Pyxplot writes all error messages, including failed assertions, to stderr. So a script which checks its results
with the assert command passes so long as no assertion fails and no error occurs.

Before running, the following files are copied into the temporary directory:

* tests/lib/*.ppl, so that tests can load shared helper functions, e.g. load "testlib.ppl"
* Any files in tests/<suite>/data/, e.g. data files for the test scripts to read
* <name>.pyxplotrc, if it exists, which is copied to .pyxplotrc so that Pyxplot reads it as a configuration file

The examples in the Pyxplot manual are also run as tests, straight from the files which the manual is built from, so a
new example needs nothing adding here unless it prints something:

* TestManualExamples runs the scripts doc/examples/ex_*.ppl, which draw the manual's figures. Each must draw all the
  figures it names, in lines of the form title = "ex_...", and Ghostscript must be able to render them.
* TestManualFragments runs the sessions doc/fragments/*.ppl, whose output is printed in the manual.

Their expected output is in tests/manual/examples/ and tests/manual/fragments/, in the same form as for other tests.

Options for a test may be given in comment lines at the top of its script, in the form "# test: <option>=<value>":

* mode=script (the default) runs the test as "pyxplot <name>.ppl". Pyxplot stops at the first error.
* mode=stdin pipes the test into "pyxplot -". Pyxplot reports each error and carries on, which suits tests of error
  messages.
* status=<n> sets the expected exit status, overriding the default described above.
* timeout=<seconds> sets how long the test may run before it is killed (default 60).
* display=<name> sets the environment variable DISPLAY, which is otherwise unset. Tests should not use the display.

The environment is made reproducible: HOME points to an empty directory (so the user's own ~/.pyxplotrc is not
read), the timezone is UTC, and the locale is C. Only the PATH, any sanitizer settings (ASAN_OPTIONS, LSAN_OPTIONS,
TSAN_OPTIONS and UBSAN_OPTIONS) and OMP_NUM_THREADS are passed through from the environment. Any occurrence of the
path of the temporary directory in the output is replaced by <TMPDIR>.

The following environment variables control the tests:

* PYXPLOT - the path of the Pyxplot binary to test (default: bin/pyxplot in the source tree)
* PYXPLOT_TEST_UPDATE=1 - overwrite the expected output of each test with its actual output, instead of checking it.
  Check the changes carefully with git diff before committing them.
* PYXPLOT_TEST_KEEP=1 - keep the temporary working directories of tests, for debugging
"""

import glob
import os
import re
import shutil
import signal
import subprocess
import tempfile
import unittest

from typing import Callable, Dict, Final, List, NamedTuple, Optional, Tuple

# The directory which holds the tests
TESTS_DIR: Final[str] = os.path.split(os.path.abspath(__file__))[0]

# Directory of Pyxplot scripts which are copied into the working directory of every test
LIB_DIR: Final[str] = os.path.join(TESTS_DIR, "lib")

# The directory which holds the Pyxplot manual, whose examples are run as tests
DOC_DIR: Final[str] = os.path.join(TESTS_DIR, "..", "doc")

# The directory which holds the expected output of the examples in the manual
MANUAL_DIR: Final[str] = os.path.join(TESTS_DIR, "manual")

# The Pyxplot binary to test
PYXPLOT: Final[str] = os.path.abspath(os.environ.get("PYXPLOT", os.path.join(TESTS_DIR, "..", "bin", "pyxplot")))

# Default number of seconds a test may run before it is killed
DEFAULT_TIMEOUT: Final[float] = 60

# Environment variables which configure sanitizers, and the number of threads OpenMP may use, which are passed through
# to Pyxplot. Setting OMP_NUM_THREADS=1 makes Pyxplot evaluate everything serially.
SANITIZER_VARIABLES: Final[List[str]] = ["ASAN_OPTIONS", "LSAN_OPTIONS", "UBSAN_OPTIONS", "TSAN_OPTIONS",
                                         "OMP_NUM_THREADS"]


class TestRun(NamedTuple):
    """
    The outcome of running a single test script.
    """
    stdout: str  # What the test wrote to stdout
    stderr: str  # What the test wrote to stderr
    status: int  # The exit status of Pyxplot
    work_dir: str  # The temporary directory the test ran in (deleted unless PYXPLOT_TEST_KEEP is set)
    figures: Dict[str, str]  # For examples in the manual, any errors from rendering each figure, indexed by its name


def read_options(script: str) -> Dict[str, str]:
    """
    Read the options for a test, given in comment lines of the form "# test: <option>=<value>" at the top of its
    script.

    :param script:
        The filename of the test script
    :return:
        Dictionary of options
    """

    options: Dict[str, str] = {"mode": "script", "timeout": str(DEFAULT_TIMEOUT)}
    with open(script) as f:
        for line in f:
            line = line.strip()
            if not line.startswith("#"):
                break
            if line.startswith("# test:"):
                for item in line[len("# test:"):].split():
                    key, _, value = item.partition("=")
                    options[key] = value
    return options


def read_expected(filename: str) -> str:
    """
    Read a file of expected output, which may not exist, in which case no output is expected.

    :param filename:
        The filename of the file of expected output
    :return:
        The expected output
    """

    if not os.path.exists(filename):
        return ""
    with open(filename, encoding="utf-8", errors="replace") as f:
        return f.read()


def populate_test_dir(script: str, work_dir: str) -> str:
    """
    Create the working directory for a test script, containing the script and any files it needs.

    :param script:
        The filename of the test script
    :param work_dir:
        The directory to create
    :return:
        The path of the copy of the script, relative to the working directory
    """

    suite_dir: Final[str] = os.path.dirname(script)
    stem: Final[str] = os.path.splitext(os.path.basename(script))[0]

    data_dir: Final[str] = os.path.join(suite_dir, "data")
    if os.path.isdir(data_dir):
        shutil.copytree(data_dir, work_dir)
    else:
        os.mkdir(work_dir)
    for item in glob.glob(os.path.join(LIB_DIR, "*.ppl")):
        shutil.copy(item, work_dir)
    shutil.copy(script, work_dir)
    rc_file: Final[str] = os.path.join(suite_dir, stem + ".pyxplotrc")
    if os.path.exists(rc_file):
        shutil.copy(rc_file, os.path.join(work_dir, ".pyxplotrc"))
    return os.path.basename(script)


def populate_manual_dir(script: str, work_dir: str) -> str:
    """
    Create the working directory for an example from the manual. The examples expect to be run from within the doc
    directory, so this is a copy of the parts of it that they use.

    :param script:
        The filename of the example
    :param work_dir:
        The directory to create
    :return:
        The path of the copy of the example, relative to the working directory
    """

    subdirectory: Final[str] = os.path.basename(os.path.dirname(script))  # Either "examples" or "fragments"

    os.mkdir(work_dir)
    shutil.copy(os.path.join(DOC_DIR, ".pyxplotrc"), work_dir)
    # Leave out the figures and LaTeX files made when the manual was last built
    shutil.copytree(os.path.join(DOC_DIR, subdirectory), os.path.join(work_dir, subdirectory),
                    ignore=shutil.ignore_patterns("eps", "tex"))
    os.makedirs(os.path.join(work_dir, "examples", "eps"))
    return os.path.join(subdirectory, os.path.basename(script))


def render_figures(work_dir: str) -> Dict[str, str]:
    """
    Check that Ghostscript can render each of the figures drawn by an example from the manual.

    :param work_dir:
        The working directory that the example ran in
    :return:
        Dictionary of any errors from Ghostscript, which are blank if it succeeded, indexed by the name of the figure
    """

    figures: Dict[str, str] = {}
    for filename in sorted(glob.glob(os.path.join(work_dir, "examples", "eps", "*.eps"))):
        # The nullpage device interprets the whole file, but does not make an image. Transparency is an extension to
        # PostScript, which Ghostscript only allows if asked.
        result: subprocess.CompletedProcess = subprocess.run(
            ["gs", "-q", "-dSAFER", "-dBATCH", "-dNOPAUSE", "-dEPSCrop", "-dALLOWPSTRANSPARENCY",
             "-sDEVICE=nullpage", filename],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=DEFAULT_TIMEOUT)
        message: str = result.stdout.decode("utf-8", errors="replace").strip()
        if (result.returncode != 0) and not message:
            message = "Ghostscript exited with status {:d}".format(result.returncode)
        if os.path.getsize(filename) == 0:
            message = "The file is empty"
        figures[os.path.splitext(os.path.basename(filename))[0]] = message
    return figures


def run_script(script: str, options: Dict[str, str], from_manual: bool = False) -> TestRun:
    """
    Run a test script in a fresh temporary directory.

    :param script:
        The filename of the test script
    :param options:
        The options for the test, as returned by read_options()
    :param from_manual:
        True if the script is an example from the manual
    :return:
        The outcome of running the script
    """

    keep: Final[bool] = bool(os.environ.get("PYXPLOT_TEST_KEEP"))

    tmp_dir: Final[str] = tempfile.mkdtemp(prefix="pyxplot_test_")
    work_dir: Final[str] = os.path.join(tmp_dir, "work")
    home_dir: Final[str] = os.path.join(tmp_dir, "home")
    os.mkdir(home_dir)

    # Populate the working directory
    populate: Final[Callable[[str, str], str]] = populate_manual_dir if from_manual else populate_test_dir
    script_name: Final[str] = populate(script, work_dir)

    env: Final[Dict[str, str]] = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "HOME": home_dir, "TZ": "UTC",
                                  "LANG": "C", "LC_ALL": "C", "TERM": "dumb"}

    if "display" in options:
        env["DISPLAY"] = options["display"]

    # Settings for sanitizers are passed through, so that the tests can be run against a build of Pyxplot with
    # AddressSanitizer, e.g. with ASAN_OPTIONS=detect_leaks=0:log_path=/tmp/asan. So is the number of threads.
    for name in SANITIZER_VARIABLES:
        if name in os.environ:
            env[name] = os.environ[name]

    # Run the test. Output is captured in files rather than pipes, since Pyxplot's helper processes inherit its
    # stdout and stderr, and if Pyxplot crashed, they could keep a pipe open indefinitely. Pyxplot is run in its own
    # process group, so that any helper processes left behind after a crash or timeout can be killed.
    stdout_file: Final[str] = os.path.join(tmp_dir, "stdout")
    stderr_file: Final[str] = os.path.join(tmp_dir, "stderr")
    try:
        if options["mode"] == "stdin":
            command: List[str] = [PYXPLOT, "-"]
            stdin_file: str = os.path.join(work_dir, script_name)
        elif options["mode"] == "script":
            command = [PYXPLOT, script_name]
            stdin_file = os.devnull
        else:
            raise ValueError("Unknown test mode <{}>".format(options["mode"]))

        with open(stdin_file, "rb") as f_in, open(stdout_file, "wb") as f_out, open(stderr_file, "wb") as f_err:
            proc = subprocess.Popen(command, stdin=f_in, stdout=f_out, stderr=f_err, cwd=work_dir, env=env,
                                    start_new_session=True)
            try:
                status: int = proc.wait(timeout=float(options["timeout"]))
            except subprocess.TimeoutExpired:
                kill_process_group(proc.pid)
                proc.wait()
                raise
            if status < 0:
                kill_process_group(proc.pid)  # Pyxplot crashed; clean up its helper processes

        with open(stdout_file, "rb") as f:
            stdout: str = f.read().decode("utf-8", errors="replace").replace(tmp_dir, "<TMPDIR>")
        with open(stderr_file, "rb") as f:
            stderr: str = f.read().decode("utf-8", errors="replace").replace(tmp_dir, "<TMPDIR>")
        figures: Final[Dict[str, str]] = render_figures(work_dir) if from_manual else {}
    finally:
        if not keep:
            shutil.rmtree(tmp_dir, ignore_errors=True)

    return TestRun(stdout=stdout, stderr=stderr, status=status, work_dir=work_dir, figures=figures)


def kill_process_group(pid: int) -> None:
    """
    Kill all of the processes in a process group, ignoring the error if they have all exited already.

    :param pid:
        The ID of the process group, which is the process ID of its leader
    :return:
        None
    """

    try:
        os.killpg(pid, signal.SIGKILL)
    except ProcessLookupError:
        pass


def update_expected(stem: str, run: TestRun) -> None:
    """
    Overwrite the files of expected output for a test with its actual output. Files for streams with no output are
    removed.

    :param stem:
        The path of the files of expected output, without their extensions
    :param run:
        The outcome of running the test
    :return:
        None
    """

    for extension, actual in ((".out", run.stdout), (".err", run.stderr)):
        filename: str = stem + extension
        if actual:
            os.makedirs(os.path.dirname(filename), exist_ok=True)
            with open(filename, "w", encoding="utf-8") as f:
                f.write(actual)
        elif os.path.exists(filename):
            os.unlink(filename)


class PyxplotScriptTest(unittest.TestCase):
    """
    Base class for the TestCase classes which run the test scripts in each suite.
    """

    maxDiff = None  # Always show the full differences between expected and actual output

    def check_script(self, script: str, manual_part: Optional[str] = None) -> None:
        """
        Run a test script, and check that its output and exit status are as expected.

        :param script:
            The filename of the test script
        :param manual_part:
            For examples from the manual, the subdirectory of the manual which contains them, "examples" or "fragments"
        :return:
            None
        """

        # The expected output of examples from the manual is kept with the other tests, not with the manual
        stem: Final[str] = (os.path.join(MANUAL_DIR, manual_part, os.path.splitext(os.path.basename(script))[0])
                            if manual_part else os.path.splitext(script)[0])

        if not os.access(PYXPLOT, os.X_OK):
            self.fail("Cannot find the Pyxplot binary <{}>. Run make first.".format(PYXPLOT))

        options: Final[Dict[str, str]] = read_options(script)
        try:
            run: Final[TestRun] = run_script(script=script, options=options, from_manual=bool(manual_part))
        except subprocess.TimeoutExpired:
            self.fail("Test timed out after {} seconds.".format(options["timeout"]))

        if os.environ.get("PYXPLOT_TEST_UPDATE"):
            update_expected(stem=stem, run=run)
            return

        expected_stdout: Final[str] = read_expected(stem + ".out")
        expected_stderr: Final[str] = read_expected(stem + ".err")
        # Examples in the manual may give warnings, but never errors
        default_status: Final[str] = "1" if os.path.exists(stem + ".err") and not manual_part else "0"
        expected_status: Final[int] = int(options.get("status", default_status))
        where: Final[str] = (" (working directory kept in <{}>)".format(run.work_dir)
                             if os.environ.get("PYXPLOT_TEST_KEEP") else "")

        if run.status < 0:
            self.fail("Pyxplot crashed with signal {:d} ({}){}.\nstderr:\n{}".format(
                -run.status, signal.Signals(-run.status).name, where, run.stderr))
        self.assertEqual(expected_stderr, run.stderr, "Unexpected output to stderr" + where)
        self.assertEqual(expected_stdout, run.stdout, "Unexpected output to stdout" + where)
        self.assertEqual(expected_status, run.status, "Unexpected exit status" + where)

        # Examples from the manual must draw all of their figures
        if manual_part:
            self.assertEqual({name: "" for name in figure_names(script)}, run.figures,
                             "Unexpected figures, or errors rendering them" + where)


def figure_names(script: str) -> List[str]:
    """
    List the names of the figures which an example from the manual draws. Before drawing each one, it sets the variable
    <title> to the figure's name. The name "null" is used for output which is not a figure.

    :param script:
        The filename of the example
    :return:
        List of the names of the figures
    """

    with open(script, encoding="utf-8") as f:
        names: Final[List[str]] = re.findall(r'^\s*title\s*=\s*"([^"]+)"', f.read(), flags=re.MULTILINE)
    return [name for name in names if name != "null"]


def make_test_method(script: str, manual_part: Optional[str] = None) -> Callable[[PyxplotScriptTest], None]:
    """
    Make a test method which runs a single test script.

    :param script:
        The filename of the test script
    :param manual_part:
        For examples from the manual, the subdirectory of the manual which contains them, "examples" or "fragments"
    :return:
        The test method
    """

    def test_method(self: PyxplotScriptTest) -> None:
        self.check_script(script=script, manual_part=manual_part)

    test_method.__doc__ = "{}/{}".format(os.path.basename(os.path.dirname(script)), os.path.basename(script))
    return test_method


def make_test_classes() -> List[Tuple[str, type]]:
    """
    Make a TestCase class for each suite of test scripts, with a test method for each script.

    :return:
        List of (class name, class) for each suite
    """

    classes: List[Tuple[str, type]] = []
    for suite_dir in sorted(glob.glob(os.path.join(TESTS_DIR, "*"))):
        if (not os.path.isdir(suite_dir)) or (suite_dir == LIB_DIR) or suite_dir.endswith("__pycache__"):
            continue
        suite: str = os.path.basename(suite_dir)
        methods: Dict[str, Callable] = {}
        for script in sorted(glob.glob(os.path.join(suite_dir, "*.ppl"))):
            stem: str = os.path.splitext(os.path.basename(script))[0]
            methods["test_{}".format(stem)] = make_test_method(script)
        if methods:
            class_name: str = "Test" + "".join(word.capitalize() for word in suite.split("_"))
            classes.append((class_name, type(class_name, (PyxplotScriptTest,), methods)))

    # Add the examples in the manual
    for manual_part, pattern in (("examples", "ex_*.ppl"), ("fragments", "*.ppl")):
        methods = {}
        for script in sorted(glob.glob(os.path.join(DOC_DIR, manual_part, pattern))):
            stem = os.path.splitext(os.path.basename(script))[0]
            methods["test_{}".format(stem)] = make_test_method(script=script, manual_part=manual_part)
        class_name = "TestManual" + manual_part.capitalize()
        classes.append((class_name, type(class_name, (PyxplotScriptTest,), methods)))
    return classes


# A Pyxplot script which lists the full name of every built-in function, including those in modules, e.g. "sin" or
# "os.path.exists", one per line
LIST_FUNCTIONS_SCRIPT: Final[str] = """
subroutine listFunctions(m, prefix) {
 foreach k in m.keys() {
  if (typeOf(m[k]) == types.function) {
   print prefix + k
  }
  if (typeOf(m[k]) == types.module) {
   call listFunctions(m[k], prefix + k + ".")
  }
 }
}
call listFunctions(defaults, "")
"""


# A Pyxplot script which lists the methods of an object of each of Pyxplot's types, one per line in the form
# "<type> <method>". Modules are listed using a new module, since built-in modules also list their contents.
LIST_METHODS_SCRIPT: Final[str] = """
m = module()
samples = {"number": 1, "string": "a", "boolean": true, "date": time.fromUnix(0), "color": rgb(1, 0, 0), \\
           "dictionary": {}, "list": [], "vector": vector(1), "matrix": matrix([1]), "fileHandle": os.tmpfile(), \\
           "function": sin, "type": types.number, "exception": exceptions.range, "module": m, "instance": m(), \\
           "null": types.null()}
foreach t in samples.keys() {
 foreach k in samples[t].methods() {
  print t, " ", k
 }
}
"""


def run_listing_script(script: str) -> List[str]:
    """
    Run a Pyxplot script which lists something about Pyxplot, and return the lines it prints.

    :param script:
        The Pyxplot script
    :return:
        The lines printed by the script
    """

    with tempfile.TemporaryDirectory(prefix="pyxplot_test_") as home_dir:
        env: Dict[str, str] = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "HOME": home_dir, "TZ": "UTC",
                               "LANG": "C", "LC_ALL": "C"}
        proc = subprocess.run([PYXPLOT, "-"], input=script.encode("utf-8"), capture_output=True,
                              env=env, cwd=home_dir, timeout=DEFAULT_TIMEOUT)
    if (proc.returncode != 0) or proc.stderr:
        raise RuntimeError("Pyxplot failed to run a listing script: {}".format(proc.stderr.decode()))
    return proc.stdout.decode("utf-8").splitlines()


def list_builtin_functions() -> List[str]:
    """
    Ask Pyxplot for the full names of all of its built-in functions.

    :return:
        List of the names, e.g. ["abs", ..., "os.path.exists", ...]
    """

    return [line.strip() for line in run_listing_script(LIST_FUNCTIONS_SCRIPT) if line.strip()]


def list_methods() -> Dict[str, List[str]]:
    """
    Ask Pyxplot for the names of the methods of each of its types.

    :return:
        Dictionary of the lists of the names of each type's methods, indexed by the name of the type
    """

    methods: Dict[str, List[str]] = {}
    for line in run_listing_script(LIST_METHODS_SCRIPT):
        words: List[str] = line.split()
        if len(words) == 2:
            methods.setdefault(words[0], []).append(words[1])
    return methods


def read_test_code(scripts: List[str]) -> str:
    """
    Read the code of a list of test scripts, ignoring comments.

    :param scripts:
        The filenames of the test scripts
    :return:
        Their code
    """

    code: List[str] = []
    for script in scripts:
        with open(script, encoding="utf-8") as f:
            code.extend(line.split("#")[0] for line in f)
    return "\n".join(code)


def function_call_pattern(name: str) -> str:
    """
    Make a regular expression which matches a call to a built-in function in a Pyxplot script.

    :param name:
        The full name of the function, e.g. "sin" or "os.path.exists"
    :return:
        The regular expression
    """

    # int_d and diff_d are called with the name of their dummy variable appended, e.g. int_dx() or diff_dy()
    if name in ("int_d", "diff_d"):
        return r"(?<![\w.])" + name + r"\w+\s*\("
    return r"(?<![\w.])" + re.escape(name) + r"\s*\("


class TestBuiltinCoverage(unittest.TestCase):
    """
    Check that the tests call every one of Pyxplot's built-in functions at least once, so that a function added to
    Pyxplot without a test makes the tests fail.
    """

    def test_every_builtin_function_is_tested(self) -> None:
        """
        builtins/coverage: every built-in function is called in at least one test script
        """

        if not os.access(PYXPLOT, os.X_OK):
            self.fail("Cannot find the Pyxplot binary <{}>. Run make first.".format(PYXPLOT))

        all_code: Final[str] = read_test_code(glob.glob(os.path.join(TESTS_DIR, "*", "*.ppl")))

        functions: Final[List[str]] = list_builtin_functions()
        self.assertGreater(len(functions), 100, "Too few built-in functions were listed")
        untested: Final[List[str]] = [name for name in functions
                                      if not re.search(function_call_pattern(name), all_code)]
        self.assertEqual([], untested, "These built-in functions are not called by any test")

    def test_every_method_is_tested(self) -> None:
        """
        methods/coverage: every method of each type <T> is called in tests/methods/<T>.ppl
        """

        if not os.access(PYXPLOT, os.X_OK):
            self.fail("Cannot find the Pyxplot binary <{}>. Run make first.".format(PYXPLOT))

        methods: Final[Dict[str, List[str]]] = list_methods()
        self.assertGreater(len(methods), 10, "Too few types were listed")

        # Methods which every object has are tested in tests/methods/object.ppl; each type's own methods in
        # tests/methods/<type>.ppl. A method call cannot be attributed to a type just by reading a script, since the
        # same method names are used by several types, so each type's methods are tested in a file of its own.
        universal: Final[List[str]] = sorted(set.intersection(*(set(m) for m in methods.values())))
        required: Dict[str, List[str]] = {"object": universal}
        for type_name, names in methods.items():
            own: List[str] = [name for name in names if name not in universal]
            if own:
                required[type_name] = own

        untested: List[str] = []
        for file_stem, names in sorted(required.items()):
            filename: str = os.path.join(TESTS_DIR, "methods", file_stem + ".ppl")
            code: str = read_test_code([filename]) if os.path.exists(filename) else ""
            untested.extend("{}.{}".format(file_stem, name) for name in names
                            if not re.search(r"\." + re.escape(name) + r"\s*\(", code))
        self.assertEqual([], untested, "These methods are not called in tests/methods/<type>.ppl")


# Create a TestCase class for each suite of tests, so that unittest can find them
for _name, _cls in make_test_classes():
    globals()[_name] = _cls
del _name, _cls  # Otherwise unittest would find the last class a second time, under the name _cls

# Do it right away if we're run as a script
if __name__ == "__main__":
    unittest.main()
