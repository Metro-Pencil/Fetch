<!-- VERSION RULE: Bump the app version by +1 (e.g. 4.0.1 -> 4.0.2 across app-version.json, ui.js, index.html, sw.js, build.gradle.kts) on EVERY edit, even a single line or word change. -->
# Room Logger Android APK (v4.0.0)

This kit includes the native Android WebView + Home-Screen Widget app (`android_app/`) and the automatic GitHub Actions APK builder (`.github/workflows/build-apk.yml`).

## Key Capabilities in v4.0.0
- **Self-Updating Web Dashboard (GitHub OTA)**: Whenever you push dashboard updates (`index.html`, `*.js`, `*.css`, `app-version.json`) to GitHub, the APK automatically checks `app-version.json` on launch, downloads the updated web bundle into internal storage, and reloads — no APK reinstall needed for web updates.
- **In-Place APK Upgrades**: `build-apk.yml` builds a release APK signed with a persistent release keystore (`android_app/app/roomlogger-release.jks`, or optional `ANDROID_KEYSTORE_BASE64` GitHub Secret) and a monotonically increasing `versionCode`. After replacing any older debug-signed APK once, every future APK updates cleanly in place without uninstalling.
- **Native Settings Persistence**: RTDB host/secret, GitHub PAT/repo/branch, weather coordinates, and all preferences are mirrored to Android `SharedPreferences` and survive restarts and updates.
- **Download Notifications**: All exported JSON/diagnostics/backup files and HTTP downloads post Android status-bar notifications and toasts confirming completion (with file size and tap-to-open) or failure.
- **High-DPI Widget Graphs & Setup Alerts**: Home-screen widgets render sparklines at native high-DPI resolution matching exact resized dimensions and clearly indicate when Firebase host or RTDB key is missing/rejected.

## How to build your APK (Zero local setup)
1. Extract `room-logger-v4.0.0.zip` into the root of your `metro-pencil/Fetch` repository and push to `main`.
2. Open **GitHub → Actions → Build Android Dashboard APK**.
3. Once finished (~2 minutes), download `RoomLogger.apk` from **Artifacts** or from `https://metro-pencil.github.io/Fetch/apk/RoomLogger.apk`.
4. Note: If you have an older debug-signed APK (`v3.37.3` or earlier) installed, uninstall it **one last time** before installing `v4.0.0`. Every release from `v4.0.0` onward will install as an in-place **Update**.
