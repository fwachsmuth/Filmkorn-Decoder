# Filmkorn Decoder
*Farbnegative in DaVinci Resolve*

Vor vier Jahren habe ich das uralte Plug-in [kaliscope colorNegInvert](https://github.com/edubois/kaliscope/issues/1) auf Macs mit Apple-Chip zum Laufen gebracht. Das war ziemlich mühsam. Und so richtig gefallen hat mir das Plug-in nie. Nach der Umkehrung ließen sich die Bilder oft kaum noch graden. Eine Einstellung für mehrere Szenen zu finden, bei der Farben und Kontrast stimmten, war manchmal zum Verzweifeln.

Also habe ich noch mal von vorn angefangen. Diesmal wollte ich nachbilden, was beim Kopieren eines Farbnegativs auf Positivfilm passiert. Die ersten Ergebnisse waren so vielversprechend, dass ich gleich noch alles eingebaut habe, was mir bisher gefehlt hatte.

Hier ist **Filmkorn Decoder**, ein kostenloses OFX-Plug-in, das aus gescannten Farbnegativen perfekte Positive macht!

* Optimiert für lineare RAW-Dateien mit 10, 12, 14 oder mehr Bit pro Kanal
* Farbmanagement ohne zusätzliche CST-Nodes. Die Farbregler in Resolve reagieren so, wie du es von gutem Videomaterial kennst. Das gilt auch für die Log Wheels.
* Die eingebaute Flatfield-Korrektur gleicht Vignettierung und ungleichmäßige Beleuchtung beim Scannen aus.
* RAW und CinemaDNG mit bis zu 24 Megapixeln und 8192 Pixeln Breite (nur in Resolve Studio)
* **SDR und HDR aus demselben Projekt mit demselben Grading** (nur in Resolve Studio). Darüber freue ich mich am meisten. In Farbnegativen steckt ein unglaublicher Belichtungsspielraum. Auf einem Mac oder iPad mit XDR-Display sieht das fast aus wie eine richtige Filmprojektion!
* GPU-Beschleunigung mit Metal, CUDA oder OpenCL
* [Filmkorn Decoder 1.0.1 herunterladen](https://github.com/fwachsmuth/Filmkorn-Decoder/releases/tag/v1.0.1) für Macs mit Apple-Chip oder Windows x64. Das Mac-Paket enthält die Vorgaben für Studio. Unter Windows wählst du Free oder Studio. Da die MSI-Datei unsigniert ist, zeigt Windows möglicherweise einen unbekannten Herausgeber an.

## Schnellstart

> [!IMPORTANT]
> Hast du mit dem Filmkorn Raw Scanner und Firmware 1.0.0 oder älter gescannt? Korrigiere vor dem Import der DNGs einmal pro Scan die Farbangaben mit dem **Filmkorn DNG Tool**.
>
> [Mac (Apple-Chip, ZIP)](https://github.com/fwachsmuth/Filmkorn-Raw-Scanner/releases/download/dng-tool-v0.1.2/Filmkorn-DNG-Tool-macOS.zip) · [Windows x64](https://github.com/fwachsmuth/Filmkorn-Raw-Scanner/releases/download/dng-tool-v0.1.2/Filmkorn-DNG-Tool-Windows-x64.exe) · [Windows ARM64](https://github.com/fwachsmuth/Filmkorn-Raw-Scanner/releases/download/dng-tool-v0.1.2/Filmkorn-DNG-Tool-Windows-ARM64.exe) · [Windows x86](https://github.com/fwachsmuth/Filmkorn-Raw-Scanner/releases/download/dng-tool-v0.1.2/Filmkorn-DNG-Tool-Windows-x86.exe)

* Schließe DaVinci Resolve und starte das Installationsprogramm.
* Für die Vorgaben öffnest du ein leeres Projekt und wählst **Workspace → Scripts → Install Filmkorn Presets**.
* Richte das [Farbmanagement für dein Projekt](https://github.com/fwachsmuth/Filmkorn-Decoder/wiki/Getting-started#setup) ein.
* Importiere deine gescannten Negative oder Positive, am besten als RAW-Dateien.
* Teile die Filmrolle in Szenen auf und fasse alle Clips der Rolle in einer Gruppe zusammen.
* Ziehe **Filmkorn Decoder** aus dem Effects-Panel auf einen der ersten Nodes in Group Pre-Clip. Damit legst du die Grundkorrektur für die ganze Rolle fest.
* Stimme die einzelnen Szenen mit den Primaries, Log Wheels oder HDR Wheels in den Clip-Nodes ab.
* Exportiere deinen Film in SDR, HDR oder beidem. Viel Spaß beim Anschauen!

Die [Anleitung für den Einstieg](https://github.com/fwachsmuth/Filmkorn-Decoder/wiki/Getting-started) und das achtminütige Video zeigen dir die Schritte im Detail.

[![Filmkorn Decoder im Einsatz](https://i.ytimg.com/vi/3RveZm0ggNo/maxresdefault.jpg)](https://youtu.be/3RveZm0ggNo)

▶ [Auf YouTube ansehen](https://youtu.be/3RveZm0ggNo) · 8 Min.

## Handbuch

Die ausführliche Anleitung findest du im [Projekt-Wiki](https://github.com/fwachsmuth/Filmkorn-Decoder/wiki/).

## Unterstützung

Filmkorn Decoder ist kostenlos und quelloffen. Wenn dir das Plug-in hilft, deine Filme einem größeren Publikum zu zeigen, *und* du es dir leisten kannst, freue ich mich über ein paar Meter Super-8-Film. 🎞️

Das motiviert mich auch, das Plug-in weiterzupflegen. :)

[![Mit PayPal spenden](https://img.shields.io/badge/Donate-PayPal-0070BA?style=for-the-badge&logo=paypal&logoColor=white)](https://www.paypal.me/fwachsmuth)

## Selbst kompilieren

Du brauchst CMake ab 3.21, die Boost-Header ab 1.88 und Xcode (Apple-Chip) oder Visual Studio 2022 (Windows x64). Gib den Pfad zum Ordner `Developer/OpenFX` deiner Resolve-Installation an.

```sh
cmake -S . -B build -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release "-DFILMKORN_OFX_SDK=/path/to/Developer/OpenFX"
cmake --build build --config Release --target FilmkornDecoder
```

Für GPU-Beschleunigung ergänze den ersten Befehl auf dem Mac um `-DFILMKORN_ENABLE_METAL=ON` oder unter Windows um `-DFILMKORN_WINDOWS_GPU=ON` (CUDA Toolkit und OpenCL-Header erforderlich).
