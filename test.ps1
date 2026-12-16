# ZZPlug - the USB logic on the host: native gcc in WSL.
#  1. test/simtest.c + test/sim.c + src/core.c: the simulated ZZ9000 bus (a second)
#  2. test/a314test.c + src/a314usb.c: the A314 bridge against the real usbbridge.py
#     (python3, with a pretend pyusb), next to the simulated ZZ9000 (a few seconds)
#  3. test/wifitest.c + src/wifi.c: the RTL8712 WiFi adapter against a simulated chip
$ErrorActionPreference = "Stop"
$wslRoot = ($PSScriptRoot -replace '^([A-Za-z]):', { '/mnt/' + $_.Groups[1].Value.ToLower() }) -replace '\\','/'
$cc = "gcc -O2 -Wall -Wextra -Wno-unused-parameter"
wsl -e bash -lc "cd '$wslRoot' && mkdir -p build && $cc -o build/simtest test/simtest.c test/sim.c src/core.c src/hid.c src/msd.c src/hidrep.c && ./build/simtest"
$sim = $LASTEXITCODE
wsl -e bash -lc "cd '$wslRoot' && $cc -o build/a314test test/a314test.c test/sim.c src/core.c src/msd.c src/report.c src/a314usb.c && ./build/a314test && echo '=== and with A314 1.3''s own bridge' && ZZP_BRIDGE=upstream ./build/a314test"
$a314 = $LASTEXITCODE
wsl -e bash -lc "cd '$wslRoot' && $cc -o build/wifitest test/wifitest.c src/wifi.c src/wpa.c src/core.c && ./build/wifitest"
$wifi = $LASTEXITCODE
if ($sim -ne 0 -or $a314 -ne 0 -or $wifi -ne 0) { Write-Host "FAILED (simtest $sim, a314test $a314, wifitest $wifi)"; exit 1 }
