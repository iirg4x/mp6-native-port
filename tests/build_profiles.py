"""Native test configurations available in this source tree."""
from contextlib import nullcontext
from unittest import mock

from tools import build

PROFILES = (False,)


def compiler_flags(developer=False):
    flags = []
    return flags


def native_mode(developer):
    mode = nullcontext()
    return mode
