#!/usr/bin/env python3
"""Run microwakeword.model_train_eval without TensorBoard installed.

TensorFlow 2.22 raises TBNotInstalledError on tf.summary.scalar when the
tensorboard package is missing.  Training itself does not need it, so the
summary API is replaced with no-ops; metrics are still printed to stdout.
"""

from __future__ import annotations

import runpy
import sys

import tensorflow as tf


class _NullWriter:
    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False

    def as_default(self):
        return self

    def flush(self):
        pass


tf.summary.scalar = lambda *a, **k: None
tf.summary.create_file_writer = lambda *a, **k: _NullWriter()

if __name__ == "__main__":
    sys.argv[0] = "microwakeword.model_train_eval"
    runpy.run_module("microwakeword.model_train_eval", run_name="__main__")
