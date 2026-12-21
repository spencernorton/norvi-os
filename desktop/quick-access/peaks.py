# SPDX-License-Identifier: GPL-2.0-or-later
"""Server-side PulseAudio peak meters for one open Quick Access menu.

GNOME Shell's mixer exposes volume and routing, but not signal levels. Use
libpulse's peak detector like GNOME Sound. Each channel delivers at most 12
mono floats per second. No PCM stream, external Python modules or timer.
"""
import ctypes as c
import os
import signal
import sys
import time

P, I, U, S = c.c_void_p, c.c_int, c.c_uint32, c.c_char_p
RATE = 12
FLOAT32 = 5 if sys.byteorder == 'little' else 6
DONT_MOVE, PEAK_DETECT, ADJUST_LATENCY, DONT_INHIBIT_AUTO_SUSPEND = 0x200, 0x800, 0x2000, 0x8000
CONTEXT_READY, STREAM_READY = 4, 2
NOAUTOSPAWN = 1
SOURCE_OUTPUTS = 1 << 3


class SampleSpec(c.Structure):
    _fields_ = [('format', I), ('rate', U), ('channels', c.c_uint8)]


class ChannelMap(c.Structure):
    _fields_ = [('channels', c.c_uint8), ('map', I * 32)]


class Recording(c.Structure):
    # Public pa_source_output_info prefix through corked (introspect.h).
    _fields_ = [('index', U), ('name', S), ('owner_module', U), ('client', U),
                ('source', U), ('spec', SampleSpec), ('map', ChannelMap),
                ('buffer_usec', c.c_uint64), ('source_usec', c.c_uint64),
                ('resample_method', S), ('driver', S), ('properties', P), ('corked', I)]


pulse = c.CDLL('libpulse.so.0')


def bind(name, result, *args):
    f = getattr(pulse, 'pa_' + name)
    f.restype, f.argtypes = result, args
    return f


iterate = bind('mainloop_iterate', I, P, I, P)
context_state = bind('context_get_state', I, P)
stream_state = bind('stream_get_state', I, P)
readable = bind('stream_readable_size', c.c_size_t, P)
peek = bind('stream_peek', I, P, c.POINTER(P), c.POINTER(c.c_size_t))
drop = bind('stream_drop', I, P)
unref = bind('operation_unref', None, P)


def meter(context, props, device):
    spec = SampleSpec(FLOAT32, RATE, 1)
    # maxlength, tlength, prebuf, minreq, fragsize. One peak per fragment.
    attrs = (U * 5)(-1, -1, -1, -1, c.sizeof(c.c_float))
    stream = bind('stream_new_with_proplist', P, P, S, P, P, P)(
        context, b'Quick Access level', c.byref(spec), None, props)
    flags = PEAK_DETECT | DONT_MOVE | ADJUST_LATENCY | DONT_INHIBIT_AUTO_SUSPEND
    if not stream or bind('stream_connect_record', I, P, S, P, I)(stream, device, attrs, flags) < 0:
        raise SystemExit(1)
    return stream


def read_peak(stream):
    data, size = P(), c.c_size_t()
    peak = None
    while readable(stream):
        if peek(stream, c.byref(data), c.byref(size)) < 0:
            raise SystemExit(1)
        if not size.value:
            break
        # If delayed, skip stale peaks rather than replaying them.
        peak = c.c_float.from_address(data.value + size.value - 4).value if data and size.value >= 4 else 0
        if drop(stream) < 0:
            raise SystemExit(1)
    return peak


def run(output, source, *clients):
    # Exit with the parent even if a silent device has stopped producing peaks.
    if c.CDLL(None).prctl(1, signal.SIGTERM, 0, 0, 0) or os.getppid() == 1:
        return
    loop = bind('mainloop_new', P)()
    api = bind('mainloop_get_api', P, P)(loop)
    props = bind('proplist_new', P)()
    put = bind('proplist_sets', I, P, S, S)
    # Standard level-meter ID excluded by GNOME's recording indicators.
    put(props, b'application.id', b'org.gnome.VolumeControl')
    put(props, b'node.passive', b'true')
    put(props, b'node.dont-reconnect', b'true')
    context = bind('context_new_with_proplist', P, P, S, P)(api, b'Quick Access levels', props)
    if bind('context_connect', I, P, S, I, P)(context, None, NOAUTOSPAWN, None) < 0:
        return
    while context_state(context) < CONTEXT_READY:
        if iterate(loop, 1, None) < 0:
            return
    if context_state(context) != CONTEXT_READY:
        return

    streams = [meter(context, props, os.fsencode(output)) if output else None, None]
    levels = [0, 0]
    previous = [0, 0]
    updated = set()
    last_emit = 0
    # Gvc reports recording clients but does not expose their source or pause
    # state. Require an uncorked application on this exact input. A device
    # move, pause or disconnect must also release the meter.
    allowed = set(map(int, clients))
    active = set()
    dirty = bool(allowed)

    @c.CFUNCTYPE(None, P, c.POINTER(Recording), I, P)
    def recording(_ctx, ptr, end, _data):
        if not end:
            info = ptr.contents
            if info.index in allowed and info.source == int(source) and not info.corked:
                active.add(info.index)

    @c.CFUNCTYPE(None, P, I, U, P)
    def changed(_ctx, _event, index, _data):
        nonlocal dirty
        if index in allowed:
            dirty = True

    if allowed:
        bind('context_set_subscribe_callback', None, P, P, P)(context, changed, None)
        op = bind('context_subscribe', P, P, I, P, P)(context, SOURCE_OUTPUTS, None, None)
        if not op:
            return
        unref(op)
    while context_state(context) == CONTEXT_READY:
        if dirty:
            dirty = False
            active.clear()
            op = bind('context_get_source_output_info_list', P, P, P, P)(context, recording, None)
            if not op:
                return
            while bind('operation_get_state', I, P)(op) == 0:
                if iterate(loop, 1, None) < 0:
                    return
            unref(op)
            if dirty:
                continue
            if active and not streams[1]:
                streams[1] = meter(context, props, source.encode())
            elif not active and streams[1]:
                bind('stream_disconnect', I, P)(streams[1])
                bind('stream_unref', None, P)(streams[1])
                streams[1] = None
        for i, stream in enumerate(streams):
            if not stream:
                levels[i] = 0
            elif stream_state(stream) == STREAM_READY:
                peak = read_peak(stream)
                if peak is not None:
                    # Suppress the noise floor below -60 dB. Lift soft speech.
                    levels[i] = round(255 * min(1, peak) ** 0.5) if peak >= .001 else 0
                    updated.add(i)
            elif stream_state(stream) > STREAM_READY:
                return
        # Pair nearby peaks into one Shell wakeup. Never wait for a suspended
        # channel or delay clearing the last visible signal.
        if levels != previous and (not all(streams) or len(updated) == 2 or
                                   0 in levels or time.monotonic() - last_emit >= 1 / RATE):
            print(*levels, flush=True)
            previous[:] = levels
            last_emit = time.monotonic()
            updated.clear()
        if iterate(loop, 1, None) < 0:
            return


if __name__ == '__main__':
    run(*sys.argv[1:])
