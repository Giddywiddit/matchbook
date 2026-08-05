# Market data

Large data files are **not** committed (see `.gitignore`); this file records
exactly what was used and where to get it.

## NASDAQ TotalView-ITCH 5.0 — full session, 2019-12-30

- **File:** `12302019.NASDAQ_ITCH50.gz` (3,524,013,057 bytes gzipped,
  8,251,407,909 bytes raw, 268,744,780 messages)
- **Source:** NASDAQ's public sample-file server:
  `https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/12302019.NASDAQ_ITCH50.gz`
- **License/terms:** published by NASDAQ as free sample data for development
  and testing of ITCH feed handlers (no registration required at the time of
  download, 2026-08-05). Not redistributed here — download it from the
  source above.
- **Integrity:** the server's companion `.md5sum` URL returned 404 at
  download time, so integrity was verified by (a) exact byte size match with
  the server's directory listing, (b) `gzip -t` passing, and (c) a clean
  end-to-end parse of all 268.7M messages.
  Local MD5 for reproducibility: `23514ef98821448a3f8f4c5b4095f3f5`.

## Reproduce the reconstruction

```sh
cmake --preset release && cmake --build --preset release
./build/release/itch/itch_rebuild data/12302019.NASDAQ_ITCH50.gz
```

Expected result (measured 2026-08-05, macOS/arm64): `CLEAN RECONSTRUCTION` —
feed-stated vs book-derived executions match exactly (5,822,741 executions,
711,223,674 shares), zero unknown refs / over-executions / over-cancels /
duplicate refs, zero crossed top-of-book sightings across 3.5M in-session
checks on the AAPL/MSFT/SPY/TSLA/AMD watchlist.
