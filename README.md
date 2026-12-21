# Filmkorn Decoder Plugin
*Using (Color) Negatives in Davinci Resolve*

Four years ago, I hot-fixed the ancient [kaliscope colorNegInvert](https://github.com/edubois/kaliscope/issues/1) plugin for Davinci Resolve, to work on Silicon Macs. That was quite a pain — and I never really liked that plugin. Its conversion approach was naive and gave output that was often barely gradable, especially not with grades that worked across scenes. Getting contrast and colors right was really a challenge and often frustrating.

Instead of fixing it further, I started from scratch, mimicking the actual physics that happen when color negatives become color prints. The initial results were so promising that I went further and added all the things I always missed.

Say hello to **Filmkorn Decoder**, a free ofx plugin that turns color negative scans into perfect positives!

Features:
* Optimized for raw files (linear input), with 10, 12, 14 or more bits per channel
* Fully color managed without the need for any CST nodes. Resolve’s Grading Tools just respond like they respond to good video footage, including Log Wheels.
* Built-in flat field correction for loss-less elimination of scanning vignettes and uneven light sources
* Supports up to 24 MP Raw Files / CinemaDNG with up to 8192 px (Resolve Studio only)
* **SDR and HDR output from one project/grade** (Resolve Studio only). This is what makes me most happy — color neg has an incredible latitude and if you have e.g. a Mac or iPad with an XDR display, the results look incredibly dynamic, really resembling a proper projection!
* Really fast thanks to careful GPU acceleration (Metal, CUDA, OpenCL). No stutter from this plugin!
* [Download Filmkorn Decoder 1.0.1](https://github.com/fwachsmuth/Filmkorn-Decoder/releases/tag/v1.0.1) for Apple silicon or Windows x64. The Mac package includes Studio presets. On Windows, choose Free or Studio. Windows may show an unknown publisher because the MSI is unsigned.

## Quick Start

> [!IMPORTANT]
> If you scanned with Filmkorn Raw Scanner firmware 1.0.0 or earlier, use the **Filmkorn DNG Tool** to correct the color tags before importing your DNGs. You only need to do this once per scan.
>
> [Mac (Apple silicon, ZIP)](https://github.com/fwachsmuth/Filmkorn-Raw-Scanner/releases/download/dng-tool-v0.1.2/Filmkorn-DNG-Tool-macOS.zip) · [Windows x64](https://github.com/fwachsmuth/Filmkorn-Raw-Scanner/releases/download/dng-tool-v0.1.2/Filmkorn-DNG-Tool-Windows-x64.exe) · [Windows ARM64](https://github.com/fwachsmuth/Filmkorn-Raw-Scanner/releases/download/dng-tool-v0.1.2/Filmkorn-DNG-Tool-Windows-ARM64.exe) · [Windows x86](https://github.com/fwachsmuth/Filmkorn-Raw-Scanner/releases/download/dng-tool-v0.1.2/Filmkorn-DNG-Tool-Windows-x86.exe)


* Quit DaVinci Resolve and run the installer.
* To add the presets, open an empty project and choose **Workspace → Scripts → Install Filmkorn Presets**.
* Set up [color management for your project](https://github.com/fwachsmuth/Filmkorn-Decoder/wiki/Getting-started#setup).
* Import your scanned negatives (or positives), ideally scanned as raw files
* Split the imported film roll into scenes and group all its clips
* Use the **Filmkorn Decoder** plugin (Effects panel) on a Pre-Clip node. It should run very early in the chain and outputs a base grade for the entire film roll
* Use regular built-in grading tools (Primary Wheels, Log Wheels, HDR Wheels etc) in regular Clip Color nodes to grade each scene
* Export as SDR and/or HDR and enjoy amazing results :)

For more detailed information, read the [Getting Started Guide](https://github.com/fwachsmuth/Filmkorn-Decoder/wiki/Getting-started), or watch this 8 min video for a detailed walkthrough:

[![Filmkorn Decoder Tutorial](https://i.ytimg.com/vi/3RveZm0ggNo/maxresdefault.jpg)](https://youtu.be/3RveZm0ggNo)

▶ [Watch on YouTube](https://youtu.be/3RveZm0ggNo) · 8 min

## Instruction Manual

Check the [Project wiki](https://github.com/fwachsmuth/Filmkorn-Decoder/wiki/) for full information

## Support

Filmkorn Decoder is free and open source. If it helps you bring your films to a wider audience, *and* you can afford it, consider buying me a few meters of Super 8 film. 🎞️

That also motivates me to keep the plugin maintained. :)

[![Donate via PayPal](https://img.shields.io/badge/Donate-PayPal-0070BA?style=for-the-badge&logo=paypal&logoColor=white)](https://www.paypal.me/fwachsmuth)
[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/R0X82CURH6)

## Compilation

You'll need CMake 3.21+, Boost 1.88+ headers and Xcode (Apple silicon) or Visual Studio 2022 (Windows x64). Point CMake at Resolve’s `Developer/OpenFX` folder.

```sh
cmake -S . -B build -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release "-DFILMKORN_OFX_SDK=/path/to/Developer/OpenFX"
cmake --build build --config Release --target FilmkornDecoder
```

For GPU acceleration, add `-DFILMKORN_ENABLE_METAL=ON` (Mac) or `-DFILMKORN_WINDOWS_GPU=ON` (Windows, CUDA Toolkit and OpenCL headers) to the first command.
