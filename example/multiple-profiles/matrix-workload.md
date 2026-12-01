# Generate a synthetic table workload

Supply a running OSRM endpoint and a sampling configuration for its graph. The
hub checks two-way reachability. Each region specifies a point count and a
bounding box in west, south, east, north order. Each matrix size selects a
prefix of the same shuffled points.

For example, this configuration uses the public Monaco map in `test/data`:

```json
{
  "hub": [7.42, 43.735],
  "regions": [{"name": "sample", "count": 8, "bbox": [7.416, 43.731, 7.426, 43.741]}],
  "sizes": [4, 8]
}
```

Save it as `sampling.json` and run:

```sh
python3 scripts/generate_matrix_workload.py --base-url http://127.0.0.1:5000 \
  --sampling sampling.json --validate-tables --output workload
```

The output directory contains a manifest with file hashes and the generated
table requests. Allow at least one more location than the total sample count
in the server's table limit to accommodate the reachability hub.
