"""GIL release on blocking receive — a consumer thread blocked in
Subscriber.receive(timeout) must not stall a concurrent producer thread.
"""

from __future__ import annotations

import os
import signal
import sys
import threading
import time
from datetime import timedelta

import pytest

import kickmsg


def test_blocking_receive_does_not_stall_other_thread(shm_name, small_cfg):
    region = kickmsg.SharedRegion.create(
        shm_name, kickmsg.ChannelType.PubSub, small_cfg, "test")
    pub = kickmsg.Publisher(region)
    sub = kickmsg.Subscriber(region)

    received: list[bytes] = []
    consumer_started = threading.Event()

    def consumer():
        consumer_started.set()
        # 500 ms is plenty — GIL release lets the producer thread publish
        # immediately; the futex wakes us up on commit; total wall time
        # should be milliseconds, not approaching the timeout.
        got = sub.receive(timedelta(milliseconds=500))
        if got is not None:
            received.append(got)

    t = threading.Thread(target=consumer)
    t.start()
    # Wait until the consumer is in its receive() call — without GIL
    # release, our next line would deadlock here.
    assert consumer_started.wait(timeout=1.0)

    # Give the consumer a moment to actually enter the blocking call.
    # Without GIL release, this send would never run until the receive
    # timed out.  With GIL release, it runs immediately.
    pub.send(b"unblocked")

    t.join(timeout=2.0)
    assert not t.is_alive(), "consumer thread did not return — GIL not released?"
    assert received == [b"unblocked"]


@pytest.mark.skipif(sys.platform == "win32", reason="SIGINT delivery differs")
@pytest.mark.parametrize("method", ["receive", "receive_view"])
def test_sigint_interrupts_blocking_receive(shm_name, small_cfg, method):
    region = kickmsg.SharedRegion.create(
        shm_name, kickmsg.ChannelType.PubSub, small_cfg, "test")
    sub = kickmsg.Subscriber(region)

    # A background job starts with SIGINT ignored.
    previous = signal.signal(signal.SIGINT, signal.default_int_handler)
    try:
        timer = threading.Timer(0.1, os.kill, (os.getpid(), signal.SIGINT))
        start = time.monotonic()
        timer.start()
        with pytest.raises(KeyboardInterrupt):
            getattr(sub, method)(timedelta(seconds=3))
        assert time.monotonic() - start < 2.0
    finally:
        signal.signal(signal.SIGINT, previous)


def test_receive_honours_a_timeout_longer_than_one_slice(shm_name, small_cfg):
    region = kickmsg.SharedRegion.create(
        shm_name, kickmsg.ChannelType.PubSub, small_cfg, "test")
    sub = kickmsg.Subscriber(region)

    start = time.monotonic()
    assert sub.receive(timedelta(milliseconds=250)) is None
    assert time.monotonic() - start >= 0.25
