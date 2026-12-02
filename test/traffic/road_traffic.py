"""Small, coordinate-public, end-to-end road-entry matrix and route regression."""
import argparse
import json
from pathlib import Path
import sqlite3
import struct
import subprocess
import sys
import tempfile


def run_fixture(build, source, root):
    graph = root / 'roads.osrm'
    osm = root / 'roads.osm'
    osm.write_text("""<osm version="0.6">
<node id="1" lat="50" lon="10"/><node id="2" lat="50" lon="10.02"/>
<node id="3" lat="50" lon="10.03"/>
<way id="10"><nd ref="1"/><nd ref="2"/><tag k="highway" v="primary"/></way>
<way id="20"><nd ref="2"/><nd ref="3"/><tag k="highway" v="primary"/></way></osm>""")
    def tool(name):
        return str(build / name)
    def run(*args, ok=True):
        result = subprocess.run(args, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if (result.returncode == 0) != ok:
            raise AssertionError(f'{args[0]} returned {result.returncode}: {result.stderr}')
        return result.stdout
    run(tool('osrm-extract'), '-t', '1', '-p', str(source/'profiles/testbot.lua'),
        '--data_version', 'fixture', str(osm))
    run(tool('osrm-contract'), '-t', '1', str(graph))
    snapshot = root/'weekly.sqlite'
    with sqlite3.connect(snapshot) as db:
        db.executescript('CREATE TABLE metadata(value TEXT); CREATE TABLE profiles(id INTEGER, delays BLOB);'
                         'CREATE TABLE arcs(a INTEGER,b INTEGER,profile INTEGER,fraction REAL,metres REAL);')
        db.execute('INSERT INTO metadata VALUES(?)', (json.dumps({'format': 1, 'datasetVersion': 'fixture'}),))
        second = [120000 if 96+32 <= i < 192 else 300000 if 192 <= i < 288 else 0 for i in range(672)]
        for i, profile in enumerate(([600000]*672, second), 1):
            db.execute('INSERT INTO profiles VALUES(?,?)', (i,struct.pack('<672i',*profile)))
        db.executemany('INSERT INTO arcs VALUES(?,?,?,?,?)', [(1,2,1,1.,1.),(2,3,2,1.,1.)])
    prepare = (sys.executable, str(source/'scripts/road-traffic.py'))
    index = root/'traffic.rtw'
    run(*prepare, 'prepare', str(graph), str(snapshot), str(index))
    def calendar(date):
        out = root / date
        run(*prepare, 'calendar', date, 'Europe/Berlin', str(out))
        return out
    tue,wed = calendar('2026-12-01'),calendar('2026-12-02')
    for date, count in [('2026-03-29',277),('2026-10-25',301)]:
        buf = calendar(date).read_bytes()
        magic, epoch, samples, n = struct.unpack_from('<4sqII',buf)
        assert magic == b'RTC1' and samples == count
        slots = struct.unpack_from(f'<{n}H',buf,20)
        assert slots[0] == 6*96
        assert slots[8:12] == ((588,589,590,591) if count==277 else (584,585,586,587))
        if count==301:
            assert slots[12:16]==slots[8:12]
    pts = root/'locations'
    pts.write_text('10.00 50\n10.03 50\n')
    native=(tool('osrm-traffic-matrix'),'--graph',str(graph),'--traffic',str(index),
            '--locations',str(pts),'--threads','2')
    a,b,ref=root/'a.ftm',root/'b.ftm',root/'ref.ftm'
    run(*native,'--calendar',str(tue),'--output',str(a),'--calendar',str(wed),'--output',str(b))
    for cal,expected in [(tue,a),(wed,b)]:
        run(*native,'--calendar',str(cal),'--output',str(ref))
        assert expected.read_bytes()==ref.read_bytes()
    def load(path):
        data=path.read_bytes()
        magic,n,samples,start=struct.unpack_from('<4sIIq',data)
        assert (magic,n,samples)==(b'FTM1',2,289)
        width=12+4*samples
        assert len(data)==20+4*width
        return start,[struct.unpack_from(f'<{samples+3}I',data,20+i*width) for i in range(4)]
    start,cells=load(a)
    for diagonal in (0,3):
        assert not any(cells[diagonal])
    forward,reverse=cells[1],cells[2]
    assert forward[0]>0 and forward[1]>0 and reverse[0]>0 and not any(reverse[3:])
    # The vehicle enters the second road after 08:00 on the 07:55 departure.
    assert forward[3+7*12+8]==600 and forward[3+7*12+11]==720
    assert load(b)[1][1][3+7*12+11]==900
    for seconds in (0, 7*3600+55*60, 7*3600+47*60+13, 86400):
        duration=json.loads(run(*native,'--calendar',str(tue),'--depart-at',str(start+seconds)))['duration']
        k,r=divmod(seconds,300)
        expected=forward[0]+forward[3+k]+r/300*(forward[3+min(k+1,288)]-forward[3+k])
        assert abs(duration-expected)<1e-8
    run(*native,'--calendar',str(tue),'--depart-at',str(start-1),ok=False)
    before=ref.read_bytes()
    broken=root/'wrong.rtw'
    bad=bytearray(index.read_bytes())
    bad[12]^=1
    broken.write_bytes(bad)
    invalid=list(native)
    invalid[invalid.index(str(index))]=str(broken)
    run(*invalid,'--calendar',str(tue),'--output',str(ref),ok=False)
    assert ref.read_bytes()==before
    with sqlite3.connect(snapshot) as db:
        db.execute('UPDATE metadata SET value=?',(json.dumps({'format':1,'datasetVersion':'other'}),))
    run(*prepare,'prepare',str(graph),str(snapshot),str(index),ok=False)


if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('build',type=Path)
    parser.add_argument('source',type=Path)
    args=parser.parse_args()
    with tempfile.TemporaryDirectory() as name:
        run_fixture(args.build.resolve(),args.source.resolve(),Path(name))
