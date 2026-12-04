#!/usr/bin/env python3
"""Analyse an echo-canceller test capture from a LibreEcho Echo.

waked records one when /run/libreecho-audio/aec-capture.request appears (see
AEC_CAPTURE_* in src/adapter/waked.c; `le-dev aec-capture` does all of this).
The file is 16 kHz, 4 interleaved S16LE channels: microphone (micd's beam),
the reference the canceller used, the canceller's output (what the wake
engine hears) and flags (1 = playback, 2 = voice).

Prints, for the playback part of the capture:
  * levels of the microphone, reference and output (dBFS),
  * echo removed (ERLE) per second and overall: mic energy over output energy,
    so it reads low while someone talks over the music,
  * where the echo sits against the reference (GCC-PHAT on mic vs reference):
    with the alignment working it is ~10 ms; far more means wasted filter,
    a negative value means the reference arrives too late to cancel,
  * how much of the output still correlates with the reference (residual echo).

Writes mic.wav, reference.wav and output.wav next to the capture so the
three can be compared by ear.

Usage: aec_analyze.py CAPTURE.raw [--no-wav]
Needs numpy (pip3 install numpy).
"""
import os
import sys
import wave

RATE = 16000
CHANNELS = 4


def load(path):
    import numpy as np
    data = np.fromfile(path, dtype='<i2')
    frames = len(data) // CHANNELS
    if frames == 0:
        raise SystemExit('capture is empty: %s' % path)
    data = data[:frames * CHANNELS].reshape(frames, CHANNELS)
    return (data[:, 0].astype(np.float64), data[:, 1].astype(np.float64),
            data[:, 2].astype(np.float64), data[:, 3].astype(np.int32))


def dbfs(x):
    import numpy as np
    p = float(np.mean(x * x)) / (32768.0 ** 2) if len(x) else 0.0
    return 10.0 * np.log10(p) if p > 1e-12 else -120.0


def gcc_phat(sig, ref, max_lag):
    """Lag (samples) by which sig trails ref, and peak sharpness (dB)."""
    import numpy as np
    n = 1
    while n < len(sig) + len(ref):
        n *= 2
    s = np.fft.rfft(sig, n)
    r = np.fft.rfft(ref, n)
    cross = s * np.conj(r)
    cross /= np.abs(cross) + 1e-12
    cc = np.fft.irfft(cross, n)
    cc = np.concatenate((cc[-max_lag:], cc[:max_lag + 1]))
    peak = int(np.argmax(np.abs(cc)))
    sharp = np.abs(cc[peak]) / (np.mean(np.abs(cc)) + 1e-12)
    return peak - max_lag, 20.0 * np.log10(sharp)


def write_wav(path, samples):
    import numpy as np
    with wave.open(path, 'wb') as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(np.clip(samples, -32768, 32767).astype('<i2').tobytes())


def main(argv):
    try:
        import numpy as np
    except ImportError:
        raise SystemExit('aec_analyze.py needs numpy: pip3 install numpy')
    args = [a for a in argv[1:] if not a.startswith('--')]
    if len(args) != 1:
        raise SystemExit(__doc__)
    path = args[0]
    mic, ref, out, flags = load(path)
    seconds = len(mic) / RATE
    playing = (flags & 1) != 0
    voice = (flags & 2) != 0
    print('capture: %.1f s, playback in %.0f%%, voice flagged in %.0f%%' %
          (seconds, 100.0 * playing.mean(), 100.0 * voice.mean()))
    if not playing.any():
        print('no playback in this capture: start music, then capture again')
    else:
        m, r, o = mic[playing], ref[playing], out[playing]
        print('levels during playback: mic %.1f dBFS, reference %.1f dBFS, '
              'output %.1f dBFS' % (dbfs(m), dbfs(r), dbfs(o)))
        print('echo removed overall: %.1f dB' %
              (10.0 * np.log10(np.sum(m * m) / (np.sum(o * o) + 1.0))))
        per_second = []
        for start in range(0, len(mic) - RATE + 1, RATE):
            sl = slice(start, start + RATE)
            if playing[sl].mean() < 0.9:
                continue
            e = 10.0 * np.log10(np.sum(mic[sl] ** 2) /
                                (np.sum(out[sl] ** 2) + 1.0))
            per_second.append((start // RATE, e, voice[sl].mean() > 0.2))
        if per_second:
            print('echo removed per second (* = voice flagged, reads low):')
            print('  ' + '  '.join('%d:%.0f%s' % (t, e, '*' if v else '')
                                   for t, e, v in per_second))
            quiet = [e for _, e, v in per_second if not v]
            if quiet:
                quiet.sort()
                print('  median without voice: %.1f dB' % quiet[len(quiet) // 2])
        max_lag = int(0.3 * RATE)
        lag, sharp = gcc_phat(m, r, max_lag)
        print('echo arrives %.1f ms after the reference sample the canceller '
              'used (peak %.0f dB above the mean; target ~10 ms, filter '
              'covers 0-200 ms)' % (1000.0 * lag / RATE, sharp))
        if sharp < 15.0:
            print('  -> no clear echo: too quiet to measure, or not echo')
        elif lag < 0:
            print('  -> the reference is LATE: the canceller cannot remove '
                  'this echo')
        elif lag > 0.15 * RATE:
            print('  -> most of the filter is spent on plain delay')
        lag_o, sharp_o = gcc_phat(o, r, max_lag)
        print('residual echo in the output: correlation peak %.0f dB above '
              'the mean at %.1f ms (under ~10 dB is noise)' %
              (sharp_o, 1000.0 * lag_o / RATE))
    if '--no-wav' not in argv:
        base = os.path.dirname(os.path.abspath(path))
        for name, samples in (('mic', mic), ('reference', ref),
                              ('output', out)):
            write_wav(os.path.join(base, name + '.wav'), samples)
        print('wrote mic.wav, reference.wav, output.wav in %s' % base)


if __name__ == '__main__':
    main(sys.argv)
