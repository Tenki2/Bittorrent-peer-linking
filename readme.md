# Bittorrent-peer-linking

`btclient` is a special client for testing BitTorrent

## Build

Dependencies:

- CMake and a C++17 compiler
- `libtorrent-rasterbar`
- `libcurl`
- `nlohmann_json`

From [`src/`](/home/user/Bittorrent-peer-linking/src):

```bash
cmake -S . -B build
cmake --build build
```

## Run

Torrent file example:

```bash
./build/btclient -f big.torrent -t 60 --node-role adversary
```


```

Useful flags:

- `--run-id` and `--session-id` to supply explicit identifiers.
- `--artifacts-dir` to change the base output directory.
- `--event-log` and `--summary-json` to override the default artifact paths.
- `--destination-url` or `--brain-url` to POST final artifacts as multipart form data.
- `--no-console-status` to suppress the output to the terminal.

## Docker

```bash
sudo docker build -t btclient:dev .
sudo docker tag btclient:dev ghcr.io/tenki2/btclient:dev
sudo docker push ghcr.io/tenki2/btclient:dev
```

## Artifacts

By default each run writes artifacts under:

```text
./artifacts/pending/<session_id>/
```

Files:

- `state.json`
- `session_events.ndjson`
- `session_summary.json`
