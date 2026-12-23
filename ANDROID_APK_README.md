# Room Logger Android APK Builder

This kit adds a native Android WebView app (`android_app/`) and an automatic GitHub Actions APK builder (`.github/workflows/build-apk.yml`) to your `Fetch` repository.

## Why this bypasses HTTPS blockages
The app runs a lightweight built-in HTTP server on `http://127.0.0.1:48321` with `usesCleartextTraffic="true"` and `MIXED_CONTENT_ALWAYS_ALLOW`. Because the dashboard loads from plain HTTP loopback instead of `https://`, Android never blocks `http://192.168.x.x` requests to your ESP32 or ESP32-C3 Mini, while Firebase HTTPS, file uploads, blob exports (saved to `Downloads/`), and video audio playback all work normally.

## How to build your APK (Zero local setup)
1. Extract this zip into the root of your `metro-pencil/Fetch` repository so `.github/workflows/build-apk.yml` and `android_app/` sit alongside `index.html`.
2. Commit and push to `main`.
3. Open **GitHub → Actions → Build Android Dashboard APK**.
4. Once finished (~2 minutes), download `RoomLogger.apk` either from the workflow's **Artifacts** or directly on your phone from `https://metro-pencil.github.io/Fetch/apk/RoomLogger.apk`.
5. Tap the APK on your Android phone and allow **Install unknown apps** if prompted.

Every future push that edits `index.html` or any dashboard `.js`/`.css` file automatically rebuilds `apk/RoomLogger.apk` with the latest dashboard bundled inside.
