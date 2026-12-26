# wsdr-web

Authenticated web management service (`wsdr-webd`) for `snokvist/wifi-sdr` (renamed to `snokvist/waybeam-sdr`), built on `ubuntu-24.04` for Debian 13 x86_64 / 2 GB RAM, USB 3 headless monitoring.

- `.github/workflows/wsdr-web-build.yml` — GitHub Actions build (push to `main` or manual dispatch)
- `webd/wsdr-webd.cpp`, `webd/CMakeLists.txt` — service source, links upstream `wsdrcore`
- `web/index.html` — single-file web console
- `wsdr-webd.service` — systemd unit template
- `DEPLOYMENT.md` — full deployment guide

Pushing to `main` automatically triggers the build and produces artifact `wsdr-webd-ubuntu24.04-x86_64`.
