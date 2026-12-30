# fly script examples

Run from the repository root after `make script-lib` and `make build-only`:

```sh
./build/fly script examples/json_keys.c
./build/fly script examples/json_keys.c examples/data/sample.json

./build/fly script examples/csv_cols.c
./build/fly script examples/csv_cols.c examples/data/people.csv

./build/fly script examples/toml_get.c
./build/fly script examples/toml_get.c examples/data/sample.toml pkg.name

./build/fly script examples/c_funcs.c
./build/fly script examples/c_funcs.c examples/data/sample.c

./build/fly script examples/html_ps.c
./build/fly script examples/html_ps.c examples/data/sample.html
```

| Script | Sample data | What it prints |
| --- | --- | --- |
| `json_keys.c` | `data/sample.json` | Top-level JSON object keys |
| `csv_cols.c` | `data/people.csv` | Data row count, then header names |
| `toml_get.c` | `data/sample.toml` | Value of a dotted key (`pkg.name` by default) |
| `c_funcs.c` | `data/sample.c` | Function names from a C file |
| `html_ps.c` | `data/sample.html` | Number of `<p>` elements |
