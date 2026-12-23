"""Loaded by the oracle processes of the interoperability workflow (RNC_INTEROP_PYTHONPATH).

RNS 1.6 searches a proof of work for every announce and path request it emits, at a default value of 25 and 15.8.
On a small CI runner that takes longer than many scenarios wait for a reference peer to announce, so those peers
stamp cheaply here. Since 1.6.2 it also refuses what carries no sufficient stamp, and that cannot be configured off,
so peers in scenarios that are not about stamps are told here not to. RNC_ORACLE_STAMPS chooses:

  cheap (or unset)  emit stamps of value 8, enforce nothing
  full              emit stamps of the default values, enforce nothing
  default           change nothing

The costs the oracle requires and every [stamps] option a test writes into its own configuration are untouched: a
config is read after this runs and wins, so `enforce_stamps = Yes` enforces.
"""
import builtins
import os
import sys

_import = builtins.__import__
_mode = os.environ.get("RNC_ORACLE_STAMPS") or "cheap"
_done = False


def _patched(name, *args, **kwargs):
    global _done
    module = _import(name, *args, **kwargs)
    if not _done:
        transport = sys.modules.get("RNS.Transport")
        cls = getattr(transport, "Transport", None) if transport is not None else None
        if cls is not None and hasattr(cls, "DESTINATION_VALUE") and hasattr(cls, "PR_VALUE"):
            if _mode == "cheap":
                cls.DESTINATION_VALUE = 8.0
                cls.PR_VALUE = 8.0
            cls.STAMPS_ENFORCED = False
            cls.LR_STAMPS_ENFORCED = False
            _done = True
    return module


if _mode != "default":
    builtins.__import__ = _patched
