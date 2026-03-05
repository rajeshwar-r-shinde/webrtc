# Building libdatachannel with Media Support

## Prerequisites

Before building, install the required system dependencies:

```bash
sudo apt install -y cmake build-essential libssl-dev libsrtp2-dev \
  pkg-config git
```

---

## Step-by-Step Build Guide

### 1. Clone the Repository

```bash
git clone --recursive https://github.com/paullouisageneau/libdatachannel.git
cd libdatachannel
```

> The `--recursive` flag is required to pull in all submodules.

---

### 2. Configure with CMake

Build **with media support** by setting the critical flags:

```bash
cmake -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DNO_MEDIA=OFF \
  -DUSE_GNUTLS=OFF \
  -DNO_WEBSOCKET=OFF
```

| Flag | Value | Purpose |
|------|-------|---------|
| `NO_MEDIA` | `OFF` | **Enables audio/video track support** ← critical |
| `USE_GNUTLS` | `OFF` | Use OpenSSL instead of GnuTLS |
| `NO_WEBSOCKET` | `OFF` | Keep WebSocket signaling support enabled |

---

### 3. Compile

```bash
cmake --build build -j$(nproc)
```

> `-j$(nproc)` uses all available CPU cores to speed up compilation.

---

### 4. Install

```bash
sudo cmake --install build
```

---

### 5. Refresh the Linker Cache

```bash
sudo ldconfig
```

---

## Verify Media Support

After installing, confirm that media symbols are present:

```bash
nm -D /usr/local/lib/libdatachannel.so | grep -i track
```

You should see symbols like `rtcAddTrack` and `rtcAddTrackEx`. If they appear, media support is compiled in and ready to use.

---

## Rebuild Your Application

```bash
make clean && make
export LD_LIBRARY_PATH=/usr/local/lib:$LD_LIBRARY_PATH
./video_stream
```
