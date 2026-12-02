# Typical traffic on a fixed driving route

The fork provides a native C++ API and the `osrm-traffic-matrix` command for a
traffic-aware A-to-B duration and a full-day duration matrix. It takes the normal
direct CH route between each pair of driving coordinates. It advances the clock
along that route, applying each matched directed road stretch's observed delay
in the quarter hour when the vehicle reaches it. Missing observations contribute
zero additional delay. The v1 input is an ordered list of unrestricted
coordinates. The existing HTTP route and table services use their existing costs.

## Prepare the weekly data

Build one driving graph with a unique `osrm-extract --data_version` and
`osrm-contract`. Prepare the traffic index from the same split graph files and
a weekly SQLite snapshot of directed road observations. Version and connectivity checks bind this index to the driving graph.
A fresh traffic export needs a new index. Each map refresh needs the current
export mapped against its new graph. The native query process reads the
binary index directly.

```sh
osrm-traffic-prepare prepare map.osrm weekly.sqlite weekly.rtw
osrm-traffic-prepare calendar 2026-12-01 Europe/Berlin tuesday.rtc
osrm-traffic-prepare calendar 2026-12-02 Europe/Berlin wednesday.rtc
```

The preparation script requires Python 3.9 or later and IANA time-zone data.
Service days use local midnight to local midnight, including the following
midnight sample. The calendar contains subsequent quarter hours for journeys
that cross midnight and handles skipped or repeated hours at DST transitions.

## Query a route or matrix

Use one longitude and latitude per line separated by whitespace. Coordinates
stay in input order. With exactly two locations, `--depart-at` prints a JSON
duration in seconds for the trip from the first to the second. It returns
`null` for an unreachable pair. The example departure is 07:30 in Berlin.

```sh
osrm-traffic-matrix --graph map.osrm --traffic weekly.rtw --locations pair.txt \
  --calendar tuesday.rtc --depart-at 1796106600
osrm-traffic-matrix --graph map.osrm --traffic weekly.rtw --locations locations.txt \
  --calendar tuesday.rtc --output tuesday.ftm --threads 16
```

The output is little-endian FTM1. Its header contains the magic, uint32
location count, uint32 sample count and int64 service-start Unix timestamp.
Each row-major cell contains int32 base seconds (-1 for unreachable), uint32
metres, uint32 flags (zero for unrestricted coordinates), then one uint32 delay
in seconds per five-minute departure. Nondecreasing arrivals allow the solver
to invert the curve for arrive-by queries. The A-to-B API interpolates the same
five-minute curve. The writer flushes a temporary file before publishing it.

## Reuse the selected paths for multiple days

Supplying several calendars prepares the OSRM paths once and computes the
traffic timings and a separate matrix for each day. The reusable paths belong
to that graph, traffic revision and exact ordered locations. This uses more
memory than streaming one matrix. A changed stop list or a new dataset needs a
new plan.

```sh
osrm-traffic-matrix --graph map.osrm --traffic weekly.rtw --locations locations.txt \
  --calendar tuesday.rtc --output tuesday.ftm \
  --calendar wednesday.rtc --output wednesday.ftm --threads 16
```

A C++ caller can stream a single matrix with `osrm::buildRoadTrafficMatrix`,
or retain an `osrm::RoadTrafficPlan` and use `writeMatrix` and `durationAt`.
See [the public header](../include/osrm/road_traffic.hpp).

## Regression fixture

`ctest --test-dir build -R road-traffic --output-on-failure` builds a tiny
directed-observation fixture, checks a journey crossing a rush-hour boundary,
compares a retained second day with an independent build, checks route
interpolation and DST, and rejects a mismatched graph.
