# Building the Filmkorn Decoder installers

Run the commands from the repository root in a fresh build directory. Use an isolated Python environment with the [build dependencies](resolve_setup/requirements.txt). Both packages include the same **Read Me.html**, built from the [English README](../README.md) and [German translation](resolve_setup/README.de.md). Keep both in sync. The text, logo and donation button work offline. The tutorial preview links to YouTube when opened from disk. Over HTTP or HTTPS, the guide embeds the player. Videos, donations and the wiki need a connection.

The Mac package uses the Decoder logo in Installer and as a Finder icon. A download or a copy that drops Finder metadata can lose the file icon. The Windows wizard and Installed apps use the same artwork. Explorer controls the icon for MSI files. For scan drives, copy the verified guide alongside the two release packages in the scanner checkout. The scanner puts it in **Filmkorn Tools** above the macOS and Windows folders.

Both builders generate Color Setup from the templates and the Studio preset in this checkout. Keep the original presets and notices intact. Verify the plug-in first. The commands below create local packages without installing them.

## macOS on Apple silicon

Use Python 3.14 or later, Xcode, CMake, Boost and the OpenFX SDK supplied with Resolve.

```sh
python3 -m pip install -r tools/resolve_setup/requirements.txt
sdk="/Library/Application Support/Blackmagic Design/DaVinci Resolve/Developer/OpenFX"
cmake -S . -B build/metal -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 \
  -DFILMKORN_ENABLE_METAL=ON "-DFILMKORN_OFX_SDK=$sdk"
cmake --build build/metal --parallel
ctest --test-dir build/metal --output-on-failure --no-tests=error
python3 -B tools/macos/build_installer.py --metal build/metal
```

The builder prints the working folder and verifies the expanded package. Set `work` to that folder for these checks.

```sh
python3 -B tests/check_macos_installer.py "$work/verified"
node tests/check_macos_distribution.js "$work/expanded/Distribution"
```

For distribution, supply both Developer ID identities with `--application` and `--installer`. After signing, notarizing and stapling the package, use `tools/macos/build_dmg.py` with the package path and the Python package `ds-store` installed. It takes the guide from the package and checks it against the current README.

## Windows x64

Use 64-bit CPython 3.12 for the MSI builder. It uses the standard library's `msilib` module. Build and test a Release bundle with Visual Studio 2022, the Resolve OpenFX SDK, Boost, CUDA Toolkit 12.6 Update 3 and the OpenCL headers. Set `$env:FILMKORN_OFX_SDK`, `$env:BOOST_ROOT` and `$env:OPENCL_HEADERS` to the SDK root, Boost include folder and the parent of the CL folder. Point `$env:CUDA_PATH` at the matching CUDA toolkit.

```powershell
py -3.12-64 -m pip install -r tools/resolve_setup/requirements.txt
cmake -S . -B build/win -G "Visual Studio 17 2022" -A x64 `
  "-DFILMKORN_OFX_SDK=$env:FILMKORN_OFX_SDK" "-DFILMKORN_BOOST_INCLUDE_DIR=$env:BOOST_ROOT" `
  -DFILMKORN_WINDOWS_GPU=ON "-DCUDAToolkit_ROOT=$env:CUDA_PATH" "-Dopencl_headers=$env:OPENCL_HEADERS"
cmake --build build/win --config Release --parallel 2
ctest --test-dir build/win -C Release --output-on-failure --no-tests=error
```

Set `$sha` to the verified module's lowercase SHA-256 and `$cudaLicense` to the original license file from the CUDA toolkit used for that build. The builder checks the license against the tested version. Use a new output directory for each run.

```powershell
$bundle = "build\win\ofx\Release\FilmkornDecoder.ofx.bundle"
$options = @("--bundle", $bundle, "--module-sha", $sha, "--cuda-license", $cudaLicense)
$out = New-Item -ItemType Directory -Path "build\msi-check"
$msi = Join-Path $out.FullName "Filmkorn-Decoder-V14-Windows-x64.msi"
$image = Join-Path $out.FullName "image"
py -3.12-64 -B tools\windows\build_installer.py $msi @options
if ($LASTEXITCODE) { throw "Build failed" }
$job = Start-Process msiexec.exe -ArgumentList "/a `"$msi`" /qn TARGETDIR=`"$image`"" -Wait -PassThru
if ($job.ExitCode) { throw "Extraction failed" }
py -3.12-64 -B tests\check_windows_installer.py $image @options
if ($LASTEXITCODE) { throw "Verification failed" }
Get-FileHash $msi -Algorithm SHA256
```

Check the license terms of the SDKs and any runtime you redistribute. Release signing and distribution are separate steps.
