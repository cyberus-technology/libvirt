import os
import time
import traceback
import unittest
import xml.etree.ElementTree as ET
from datetime import datetime, timezone


class JUnitTestResult(unittest.TextTestResult):
    """
    Text result that additionally writes a JUnit XML report to
    `$DBG_LOG_DIR/junit.xml`, e.g. for the GitLab test report.

    The report is rewritten after each test case, so a run that is killed,
    e.g. by a CI job timeout, still reports the finished test cases. Until
    they finish, the running test case is reported as an error and the
    remaining ones as skipped.
    """

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        # Like the logs of failed test cases, the report is only written if
        # DBG_LOG_DIR is set.
        log_dir = os.environ.get("DBG_LOG_DIR")
        self._junit_path = os.path.join(log_dir, "junit.xml") if log_dir else None
        self._junit_cases: dict[str, ET.Element] = {}
        self._junit_start: float | None = None
        self._junit_timestamp = datetime.now(timezone.utc).isoformat(timespec="seconds")

    def _junit_set(
        self,
        test: unittest.TestCase,
        outcome: str | None = None,
        message: str = "",
        details: str | None = None,
    ):
        """
        Records the result of a test case, replacing any previous one.

        :param outcome: `None` for success, otherwise the JUnit element
            name: "failure", "error", or "skipped"
        """
        if isinstance(test, unittest.TestCase):
            case = ET.Element(
                "testcase", classname=type(test).__name__, name=test._testMethodName
            )
            if self._junit_start is not None:
                case.set("time", f"{time.monotonic() - self._junit_start:.1f}")
        else:
            # Errors in class or module fixtures, e.g. a failed VM boot in
            # setUpClass(), have no test case of their own.
            case = ET.Element("testcase", classname="", name=test.id())
        if outcome:
            ET.SubElement(case, outcome, message=message).text = details
        self._junit_cases[test.id()] = case

    def _junit_set_exc(self, test, outcome: str, err, formatted: str):
        message = traceback.format_exception_only(err[1])[-1].strip()
        self._junit_set(test, outcome, message, formatted)

    def _junit_write(self):
        if not self._junit_path:
            return
        os.makedirs(os.path.dirname(self._junit_path), exist_ok=True)

        cases = list(self._junit_cases.values())
        suite = ET.Element(
            "testsuite",
            name="nixos-tests",
            timestamp=self._junit_timestamp,
            tests=str(len(cases)),
            failures=str(sum(c.find("failure") is not None for c in cases)),
            errors=str(sum(c.find("error") is not None for c in cases)),
            skipped=str(sum(c.find("skipped") is not None for c in cases)),
        )
        suite.extend(cases)
        tree = ET.ElementTree(suite)
        ET.indent(tree)
        # Write atomically, so a killed run never leaves a truncated file.
        tmp_path = f"{self._junit_path}.tmp"
        tree.write(tmp_path, encoding="utf-8", xml_declaration=True)
        os.replace(tmp_path, self._junit_path)

    def add_pending(self, suite: unittest.TestSuite | unittest.TestCase):
        """Reports all test cases of the suite as not run (yet)."""
        for test in _iter_tests(suite):
            self._junit_set(test, "skipped", "not run")
        self._junit_write()

    def startTest(self, test):
        super().startTest(test)
        self._junit_start = None
        self._junit_set(test, "error", "did not finish")
        self._junit_write()
        self._junit_start = time.monotonic()

    def addSuccess(self, test):
        super().addSuccess(test)
        self._junit_set(test)

    def addFailure(self, test, err):
        super().addFailure(test, err)
        self._junit_set_exc(test, "failure", err, self.failures[-1][1])

    def addError(self, test, err):
        super().addError(test, err)
        self._junit_set_exc(test, "error", err, self.errors[-1][1])

    def addSkip(self, test, reason):
        super().addSkip(test, reason)
        self._junit_set(test, "skipped", reason)

    def addExpectedFailure(self, test, err):
        super().addExpectedFailure(test, err)
        self._junit_set(test)

    def addUnexpectedSuccess(self, test):
        super().addUnexpectedSuccess(test)
        self._junit_set(test, "failure", "unexpected success")

    def stopTest(self, test):
        super().stopTest(test)
        self._junit_write()

    def stopTestRun(self):
        super().stopTestRun()
        # Also covers errors in class or module fixtures after the last test.
        self._junit_write()


def _iter_tests(test):
    if isinstance(test, unittest.TestSuite):
        for t in test:
            yield from _iter_tests(t)
    else:
        yield test


class JUnitTestRunner(unittest.TextTestRunner):
    """
    `TextTestRunner` that writes a JUnit XML report, see `JUnitTestResult`.

    A custom `resultclass` must derive from `JUnitTestResult`.
    """

    def __init__(self, *args, resultclass=JUnitTestResult, **kwargs):
        super().__init__(*args, resultclass=resultclass, **kwargs)
        self._suite: unittest.TestSuite | unittest.TestCase = unittest.TestSuite()

    def _makeResult(self):
        result = super()._makeResult()
        assert isinstance(result, JUnitTestResult)
        result.add_pending(self._suite)
        return result

    def run(self, test):
        self._suite = test
        return super().run(test)
