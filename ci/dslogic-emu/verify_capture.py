#!/usr/bin/env python3
import argparse
import configparser
import io
import re
import sys
import zipfile


def expected_bit(sample, channel):
    return (sample // (channel + 1)) & 1


def chunk_index(name):
    match = re.fullmatch(r"logic-1-(\d+)", name)
    return int(match.group(1)) if match else None


def verify(path, expected_samples, expected_channels):
    with zipfile.ZipFile(path) as archive:
        metadata = archive.read("metadata").decode("utf-8-sig")
        config = configparser.ConfigParser()
        config.read_file(io.StringIO(metadata))
        unitsize = config.getint("device 1", "unitsize")
        total_probes = config.getint("device 1", "total probes")
        chunks = sorted(
            ((chunk_index(name), name) for name in archive.namelist() if chunk_index(name) is not None),
            key=lambda item: item[0],
        )
        data = b"".join(archive.read(name) for _, name in chunks)

    if total_probes != expected_channels:
        raise ValueError(f"channel count mismatch: got {total_probes}, expected {expected_channels}")
    expected_unitsize = (expected_channels + 7) // 8
    if unitsize != expected_unitsize:
        raise ValueError(f"unitsize mismatch: got {unitsize}, expected {expected_unitsize}")
    if len(data) % unitsize:
        raise ValueError(f"payload length {len(data)} is not aligned to unitsize {unitsize}")
    samples = len(data) // unitsize
    mismatch_bits = 0
    first_mismatch = None
    for sample in range(samples):
        raw = int.from_bytes(data[sample * unitsize:(sample + 1) * unitsize], "little")
        for channel in range(expected_channels):
            actual = (raw >> channel) & 1
            expected = expected_bit(sample, channel)
            if actual != expected:
                mismatch_bits += 1
                if first_mismatch is None:
                    first_mismatch = (sample, channel, expected, actual)
    if samples != expected_samples:
        raise ValueError(f"sample count mismatch: got {samples}, expected {expected_samples}")
    if mismatch_bits:
        sample, channel, expected, actual = first_mismatch
        print(
            f"comparison failed: samples={samples} channels={expected_channels} mismatch_bits={mismatch_bits} first=sample:{sample},channel:{channel},expected:{expected},actual:{actual}",
            flush=True,
        )
        return 1
    print(
        f"comparison passed: samples={samples} channels={expected_channels} mismatch_bits=0",
        flush=True,
    )
    return 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("archive")
    parser.add_argument("--samples", type=int, default=4096)
    parser.add_argument("--channels", type=int, default=16)
    args = parser.parse_args()
    try:
        return verify(args.archive, args.samples, args.channels)
    except (OSError, KeyError, ValueError, zipfile.BadZipFile) as exc:
        print(f"comparison failed: {exc}", file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
