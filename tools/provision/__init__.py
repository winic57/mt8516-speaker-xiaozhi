"""Factory-style, one-entry provisioning for DingDong mini2 (LS-TOP2).

The package is intentionally independent from the runtime C++ application.
It only imports the Python standard library for planning/validation; the
hardware backend lazily imports the locally installed pyusb/pyserial stack.
"""

__version__ = "0.2.0"
