"""Exercise the missing-engine dialog without recording, network or clipboard writes."""
import os
from unittest.mock import patch, Mock
import gi
gi.require_version("Gtk", "3.0")
from dictation import Dictation, diagnostics, probe

with patch.dict(os.environ,SKYDIVE_DICTATION_PYTHON="/private/missing/python"):
    ok, source, info = probe()
    assert not ok
    report=diagnostics(source,info)
    assert "/private/" not in report and "SKYDIVE_DICTATION_PYTHON" in report
    control=Dictation(Mock())
    with patch.object(control,"record") as record, patch.object(control,"check") as check:
        control.checked_result(True,ok,source,info)
        assert control.dialog is not None
        with patch("dictation.Gtk.Clipboard.get") as clip:
            control.dialog.response(1)
            clip.return_value.set_text.assert_called_once_with(report,-1)
        control.dialog.response(2)
        check.assert_called_once_with()
        control.checked_result(False,True,source,{})
        record.assert_not_called()
print("Missing interpreter, guidance, private path exclusion, copy and mic-free retry passed")
