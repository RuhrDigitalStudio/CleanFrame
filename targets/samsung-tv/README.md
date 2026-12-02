# CleanFrame HDMI für Samsung Tizen

Version **0.1.1**, Paketkennung `CFHdmiLab1.Viewer`, Tizen-TV-Profil ab
Version 6.5. Das Widget zeigt HDMI 1 und HDMI 3 als zwei Karten. Es verwendet
`systeminfo` zur Quellenerkennung und `tvwindow` zum Umschalten. Die
Fernbedienung und der gewählte Tizen-Tonausgang regeln die Beam.

![Hinweis bei fehlendem HDMI-Signal im Browser-Test](../../docs/images/app-kein-signal.png)

## Lokal bauen und prüfen

Im Repository-Stamm. Python 3 erstellt das unsignierte Archiv. Node.js führt
die zwei Tests mit nachgebildeten Schnittstellen aus.

```sh
python targets/samsung-tv/package.py
node targets/samsung-tv/tests/test-tv-backend.cjs
node targets/samsung-tv/tests/test-ui.cjs
```

Das Paket entsteht unter `out/samsung-tv/CleanFrame-HDMI-0.1.1-unsigned.wgt`.
Für den Browser-Test im Repository-Stamm:

```sh
npm install --no-save --package-lock=false playwright@1.65.2
npx playwright install chromium --only-shell
node targets/samsung-tv/tests/test-ui-browser.cjs
```

## Auf dem TV installieren

1. Tizen Studio, Samsung TV Extension und Samsung Certificate Extension
   installieren. PC und Fernseher mit demselben lokalen Netz verbinden.
2. Auf dem TV den Entwicklermodus gemäß der Samsung-Anleitung einschalten,
   die IP des Entwicklungs-PCs eintragen und den TV neu starten. In Tizen
   Studio den Fernseher im Remote Device Manager hinzufügen und verbinden.
3. Im Certificate Manager ein Samsung-TV-Profil mit dem eigenen
   Entwicklerkonto und der DUID des verbundenen Fernsehers anlegen.
   Falls der Device Manager es verlangt, `Permit to install applications`
   für das Gerät ausführen.
4. Ein Samsung-TV-Webprojekt in Tizen Studio anlegen und dessen
   Web-Dateien und `config.xml` mit dem Inhalt von [`app/`](app)
   ersetzen. Das Projekt mit dem aktiven Zertifikatsprofil über
   **Run As → Tizen Web Application** bauen und auf dem verbundenen
   Fernseher starten.
5. Apple TV und Switch/Wii einzeln anwählen und über **Zurück** zur
   Quellenwahl wechseln. Prüfe dabei Ton und Bild am eigenen Aufbau.
   Zum Entfernen das Widget im Device Manager deinstallieren.

Der Funktionsumfang hängt von den TV-APIs und den Berechtigungen ab, die der
Fernseher für das gewählte Zertifikat zulässt. Ein erfolgreicher
Browser-Test prüft die Anwendungslogik. Der Installations- und HDMI-Test
muss für das jeweilige Gerät separat erfolgen.

[Samsung TV Device](https://developer.samsung.com/smarttv/develop/getting-started/using-sdk/tv-device.html) ·
[Samsung-Zertifikate](https://developer.samsung.com/smarttv/develop/getting-started/setting-up-sdk/creating-certificates.html) ·
[Fehlersuche](https://developer.samsung.com/smarttv/develop/faq/tizen-studio.html)

## Aufbau

- [`index.html`](app/index.html) und [`ui.css`](app/ui.css) definieren die Ansicht.
- [`ui.js`](app/ui.js) verarbeitet Tastatur, Fernbedienung und den sichtbaren Zustand.
- [`tv-backend.js`](app/tv-backend.js) verwaltet Quellenerkennung, Zeitlimits,
  Signalbeobachtung und die Übergabe an Tizen beim Verlassen der App.
