"""Timing checks for editor transitions. Run with python tools/test_filesel_log.py."""

from pathlib import Path
import unittest
from unittest.mock import patch

import analyze_filesel_log as analyzer


class EditorTimingTests(unittest.TestCase):
    def summarize(self, trace):
        with patch.object(analyzer, "read_lines", return_value=trace.splitlines()):
            return analyzer.summarize_log(Path("trace.log"))

    def test_interleaved_opens(self):
        result = self.summarize("""
[t=101ms] [editorOpen] phaseA duration=11ms file=A 1.RAF
[t=121ms] [editorOpen] phaseA duration=6ms file=B.RAF
[t=134ms] [editorOpen] phaseB deferred foreground-active file=A 1.RAF
[t=171ms] [editorOpen] phaseB start file=B.RAF
[t=201ms] [editorOpen] phaseB start file=A 1.RAF
[t=211ms] [editorOpen] phaseB start file=A 1.RAF
[t=221ms] [editorOpen] first engine preview after=131ms file=A 1.RAF
""")
        self.assertEqual(result["editor_phase_b_wait"], [50, 100])
        self.assertEqual(result["editor_foreground_deferrals"], 1)
        self.assertEqual(result["editor_first_preview"], [131])

    def test_superseded_and_missing_phases(self):
        result = self.summarize("""
[t=99ms] [editorOpen] phaseB start file=unknown.RAF
[t=101ms] [editorOpen] phaseA duration=11ms file=A.RAF
[t=152ms] [editorOpen] phaseA duration=6ms file=A.RAF
[t=202ms] [editorOpen] phaseB start file=A.RAF
[t=231ms] [editorOpen] phaseA duration=6ms file=C.RAF
[t=7ms] [editorOpen] phaseB start file=C.RAF
""")
        self.assertEqual(result["editor_phase_b_wait"], [50])
        self.assertEqual(result["editor_first_preview"], [])
        self.assertEqual(result["editor_foreground_deferrals"], 0)


if __name__ == "__main__":
    unittest.main()
