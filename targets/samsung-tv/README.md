# CleanFrame HDMI for Samsung Tizen

Version **0.1.1**, application ID `CFHdmiLab1.Viewer`, Samsung TV profile with Tizen 6.5 or later. The widget discovers the HDMI ports through `systeminfo` and uses `tvwindow` for full-screen video. The Samsung remote and the configured TV audio output control the Beam.

![No HDMI signal screen in the English browser test](../../docs/images/app-kein-signal.png)

## Build and test

Use Python 3 to package either locale from the repository root. Both builds share the same application ID, so install one language at a time.

```sh
python targets/samsung-tv/package.py --language en
python targets/samsung-tv/package.py --language de
node targets/samsung-tv/tests/test-tv-backend.cjs
node targets/samsung-tv/tests/test-ui.cjs
```

The unsigned widgets are written to `out/samsung-tv/`. To run the English browser test:

```sh
npm install --no-save --package-lock=false playwright@1.65.2
npx playwright install chromium --only-shell
node targets/samsung-tv/tests/test-ui-browser.cjs
```

To test a packaged language, extract its WGT into a temporary directory, set `CLEANFRAME_APP_DIR` to that directory, and set `CLEANFRAME_TEST_LANGUAGE` to `en` or `de` when running the browser test. The browser test uses mocked TV APIs.

## Install on a Samsung TV

1. Install Tizen Studio, the Samsung TV Extension and the Samsung Certificate Extension. Connect the PC and TV to the same local network.
2. Enable Developer Mode following Samsung's TV device guide. Enter the development PC's IP address, restart the TV and connect it through Remote Device Manager.
3. In Certificate Manager, create a Samsung TV certificate profile with your developer account and the target TV's DUID. Select **Permit to install applications** if the connected device requires it.
4. Create a Samsung TV web project and replace the template web files with the contents of [`app/`](app). For a specific release language, use the contents of its extracted unsigned widget instead. Build and install it with the active certificate profile using **Run As → Tizen Web Application**.
5. Select each HDMI source and press **Back** to return. Check picture and sound on your own setup. Use Device Manager to uninstall the app.

The unsigned WGT release assets contain the web source and artwork. They must be signed with a suitable certificate profile before installation. Available device APIs and privileges depend on your TV and certificate.

[Samsung device setup](https://developer.samsung.com/smarttv/develop/getting-started/using-sdk/tv-device.html) · [Certificate setup](https://developer.samsung.com/smarttv/develop/getting-started/setting-up-sdk/creating-certificates.html) · [Installation troubleshooting](https://developer.samsung.com/smarttv/develop/faq/tizen-studio.html)

## Code layout

- [`index.html`](app/index.html) and [`ui.css`](app/ui.css) define the layout.
- [`ui.js`](app/ui.js) handles focus, navigation and visible messages in both languages.
- [`tv-backend.js`](app/tv-backend.js) handles source discovery, native call timeouts, signal changes and safe source restoration when leaving the viewer.
