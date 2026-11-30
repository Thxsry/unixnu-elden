#!/usr/bin/env python3
"""Send one Elden HID test command while run-probe captures the USB console."""

import argparse
import fcntl
import math
import os
from pathlib import Path
import re
import select
import stat
import sys
import time


DEFAULT_DEVICE = '/dev/cu.usbmodemELDEN_XNU1'
LOG_READ_LIMIT = 4096


def coordinate(value):
    try:
        number = int(value, 10)
    except ValueError:
        number = -1
    if not 0 <= number <= 32767 or not re.fullmatch(r'[+-]?[0-9]+', value):
        raise argparse.ArgumentTypeError('coordinate must be an integer in 0..32767')
    return number


def hold_duration(value):
    number = coordinate(value)
    if not 250 <= number <= 1500:
        raise argparse.ArgumentTypeError('hold duration must be 250..1500 ms')
    return number


def positive_seconds(value):
    try:
        seconds = float(value)
    except ValueError:
        seconds = 0
    if not math.isfinite(seconds) or seconds <= 0:
        raise argparse.ArgumentTypeError('timeout must be a finite positive number of seconds')
    return seconds


def send(fd, data, deadline):
    while data:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError('timed out writing to the console')
        if select.select([], [fd], [], min(remaining, 1))[1]:
            try:
                written = os.write(fd, data)
            except BlockingIOError:
                continue
            data = data[written:]


def wait_for_completion(log, at_line_start, deadline):
    queued = False
    while (remaining := deadline - time.monotonic()) > 0:
        line = log.readline(LOG_READ_LIMIT)
        if not line.endswith(b'\n'):
            if len(line) == LOG_READ_LIMIT:
                at_line_start = False
                continue
            # At EOF the capture may still be writing this line.
            if line:
                log.seek(-len(line), os.SEEK_CUR)
            time.sleep(min(remaining, 0.05))
            continue
        if at_line_start:
            response = line.rstrip(b'\r\n')
            if response == b'ELDEN INPUT rejected':
                raise RuntimeError(response.decode('ascii'))
            if response == b'ELDEN INPUT queued':
                queued = True
            match = re.fullmatch(rb'ELDEN INPUT done rc=(-?[0-9]+)', response)
            if match:
                message = response.decode('ascii')
                if int(match[1]) != 0:
                    raise RuntimeError(message)
                return message
        at_line_start = True

    if queued:
        raise TimeoutError('timed out waiting for completion after ELDEN INPUT queued')
    raise TimeoutError('timed out waiting for an ELDEN INPUT response')


def run(args, data):
    # Reject log paths such as FIFOs without blocking while opening them.
    with open(args.log, 'rb', opener=lambda path, flags: os.open(path, flags | os.O_NONBLOCK)) as log:
        if not stat.S_ISREG(os.fstat(log.fileno()).st_mode):
            raise RuntimeError(f'USB capture log must be a regular file: {args.log}')

        # The capture process already set up the tty and owns all console reads.
        fd = os.open(args.device, os.O_WRONLY | os.O_NONBLOCK | os.O_NOCTTY)
        try:
            if not os.isatty(fd):
                raise RuntimeError(f'console is not a tty: {args.device}')
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                raise RuntimeError('an Elden HID transaction is already in progress') from None

            # Sample EOF before sending so a fast response cannot be skipped.
            offset = log.seek(0, os.SEEK_END)
            at_line_start = True
            if offset:
                log.seek(offset - 1)
                at_line_start = log.read(1) == b'\n'

            deadline = time.monotonic() + args.timeout
            send(fd, data, deadline)
            return wait_for_completion(log, at_line_start, deadline)
        finally:
            os.close(fd)


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog='Use the active capture log after ELDEN INPUT ready appears. '
               'Coordinates are native portrait, with the origin at the top left.',
    )
    parser.add_argument('--device', default=DEFAULT_DEVICE, metavar='PATH',
                        help='console path (default: %(default)s)')
    parser.add_argument('--log', type=Path, required=True, help='active run-probe usb.log')
    parser.add_argument('--timeout', type=positive_seconds, default=5.0, metavar='SECONDS',
                        help='time limit for writing and waiting for completion (default: %(default)s)')
    actions = parser.add_subparsers(dest='action', required=True)
    for action, fields in (('tap', ('x', 'y')), ('swipe', ('x1', 'y1', 'x2', 'y2'))):
        subparser = actions.add_parser(action)
        for field in fields:
            subparser.add_argument(field, type=coordinate, metavar=field.upper(),
                                   help='integer in 0..32767')
        if action == 'swipe':
            timing = subparser.add_mutually_exclusive_group()
            timing.add_argument('--interval-ms', type=int, choices=(8, 16),
                                   help='inject swipe samples at the selected interval')
            timing.add_argument('--rate-hz', type=int, choices=(120,),
                                help='schedule swipe samples on absolute 120 Hz deadlines')
        subparser.set_defaults(fields=fields)
    hold = actions.add_parser('hold', help='bounded stationary touch for gallery/long-press testing')
    hold.add_argument('x',type=coordinate);hold.add_argument('y',type=coordinate)
    hold.add_argument('duration',type=hold_duration,metavar='MS')
    hold.set_defaults(fields=('x','y','duration'))
    key = actions.add_parser('key')
    key.add_argument('button', choices=('home', 'power', 'volup', 'voldown'))
    key.set_defaults(fields=('button',))
    args = parser.parse_args()

    arguments = ' '.join(str(getattr(args, field)) for field in args.fields)
    if getattr(args, 'interval_ms', None) is not None:
        arguments += f' {args.interval_ms}'
    elif getattr(args, 'rate_hz', None) is not None:
        arguments += f' {args.rate_hz}'
    data = f'hid {args.action} {arguments}\n'.encode('ascii')
    try:
        print(run(args, data))
    except (OSError, RuntimeError) as error:
        print(f'Elden HID: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
