#!/usr/bin/env python3
"""Prepare a weekly road-delay index or a local service-day calendar for osrm-traffic-matrix."""

import argparse
import datetime as dt
import json
import math
import os
from pathlib import Path
import sqlite3
import struct
import tarfile
import tempfile
from zoneinfo import ZoneInfo


def graph_entry(graph, suffix, name):
    with tarfile.open(str(graph) + suffix) as archive:
        with archive.extractfile(name) as member:
            return member.read()


def write_index(args, out):
    version = graph_entry(args.graph, '.timestamp', '/common/timestamp')
    checksum = graph_entry(args.graph, '.edges', '/common/connectivity_checksum')
    if len(checksum) != 4 or not version:
        raise ValueError('Extract the graph with a nonempty --data_version')
    with tarfile.open(str(args.graph) + '.nbg_nodes') as archive:
        count = archive.getmember('/common/nbn_data/coordinates').size // 8
        with archive.extractfile('/common/nbn_data/osm_node_ids/packed') as packed:
            raw = packed.read()
    if len(raw) < 5 * count:
        raise ValueError('Incomplete packed OSM node IDs')
    # PackedOSMIDs stores each OSM node ID in 40 bits on the supported little-endian format.
    nodes = {int.from_bytes(raw[i*5:i*5+5], 'little'): i for i in range(count)}
    db = sqlite3.connect(args.snapshot.resolve().as_uri() + '?mode=ro', uri=True)
    try:
        meta = json.loads(db.execute('SELECT value FROM metadata').fetchone()[0])
        if meta['format'] != 1 or meta['datasetVersion'].encode() != version:
            raise ValueError('Traffic snapshot version differs from the driving graph')
        profile_count = db.execute('SELECT count(*) FROM profiles').fetchone()[0] + 1
        out.write(struct.pack('<4sIIIQ', b'RTW1', len(version), profile_count,
                              int.from_bytes(checksum, 'little'), 0))
        out.write(version)
        out.write(bytes(672*4))
        for expected, (key, data) in enumerate(db.execute('SELECT id, delays FROM profiles ORDER BY id'), 1):
            if key != expected or len(data) != 672*4:
                raise ValueError('Invalid weekly delay profile')
            out.write(data)
        arcs = 0
        for a, b, profile, share, length in db.execute('SELECT a,b,profile,fraction,metres FROM arcs'):
            if a in nodes and b in nodes:
                if not (0 < profile < profile_count and math.isfinite(length) and length > 0
                        and math.isfinite(share) and 0 <= share <= 1):
                    raise ValueError('Invalid directed traffic segment')
                out.write(struct.pack('<IIIdd', nodes[a], nodes[b], profile, share, length))
                arcs += 1
        out.seek(16)
        out.write(struct.pack('<Q', arcs))
        print(f'{profile_count-1} weekly profiles, {arcs} matched directed segments')
    finally:
        db.close()


def write_calendar(args, out):
    day = dt.date.fromisoformat(args.date)
    zone = ZoneInfo(args.timezone)
    def midnight(d):
        return int(dt.datetime.combine(d, dt.time(), zone).timestamp())
    epoch = midnight(day)
    length = midnight(day + dt.timedelta(days=1)) - epoch
    if length % 300 or epoch % 900:
        raise ValueError('Service day must align with the five-minute grid and quarter hours')
    # A leg departing near midnight can reach roads on subsequent days.
    slots = []
    for instant in range(epoch, epoch + length + 7*86400 + 900, 900):
        local = dt.datetime.fromtimestamp(instant, zone)
        slots.append(local.weekday()*96 + local.hour*4 + local.minute//15)
    out.write(struct.pack('<4sqII', b'RTC1', epoch, length//300+1, len(slots)))
    out.write(struct.pack(f'<{len(slots)}H', *slots))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    cmds = parser.add_subparsers(dest='command', required=True)
    prepare = cmds.add_parser('prepare')
    prepare.add_argument('graph', type=Path, help='extracted and contracted base .osrm path')
    prepare.add_argument('snapshot', type=Path, help='weekly SQLite snapshot of directed road observations')
    calendar = cmds.add_parser('calendar')
    calendar.add_argument('date', help='local service date YYYY-MM-DD')
    calendar.add_argument('timezone', help='IANA time zone')
    for cmd in (prepare, calendar):
        cmd.add_argument('output', type=Path)
    args = parser.parse_args()
    with tempfile.NamedTemporaryFile(dir=args.output.parent, delete=False) as tmp:
        try:
            (write_index if args.command == 'prepare' else write_calendar)(args, tmp)
            tmp.flush()
            os.fsync(tmp.fileno())
            tmp.close()
            os.replace(tmp.name, args.output)
        finally:
            Path(tmp.name).unlink(missing_ok=True)


if __name__ == '__main__':
    main()
