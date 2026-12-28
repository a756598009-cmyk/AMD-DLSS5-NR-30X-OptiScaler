OpenNR RX 7000 ViT attention kit

We found why the faster ViT attention of the RX 7000 network came out wrong at 1152x648 and 1280x720 when the
driver compiles it: its last, partly filled block of keys reads registers the driver never fills. This kit runs
the network on a test picture with the attention as it ships today and with the fix, so we can see that the fix
is right on your card and how fast it is. It also saves the machine code your driver makes for the network. It
does not install anything and does not touch your games or drivers.

What it runs, at 5 sizes (648p, 720p, 960p, 1080p, 4K), always with the driver's compiler:
 - the native attention (the speed and picture baseline);
 - the faster attention as OpenNR 0.6.10 ships it, twice;
 - the faster attention with the fix, twice;
 - the fix again with a faster way to read the weights in some matrix steps (it should give the very same
   picture), twice.

1. Unzip this folder anywhere (for example your Desktop). Keep about 1 GB free there.
2. Optional, saves a download: copy dlssnr-small.bin from an earlier kit's files\dlssnr-amd folder (or from a
   game's dlssnr-amd folder) into this kit's files\dlssnr-amd folder. Without it the kit downloads it (about
   110 MB) from the same place the OpenNR installer uses.
3. Close games and other heavy programs (browsers with video too).
4. Double-click run-test.bat. If Windows says it protected your PC, click "More info", then "Run anyway".
5. Wait. It takes about 20 to 30 minutes, plus the download.
6. When it says "Done", send us the one file it names:
   OpenNR-RX7000-mask-result-<date>.zip (next to run-test.bat; the folder opens by itself).
   Please also tell us your card and whether anything looked odd (black screen, driver reset).

If the window closes or the PC freezes, restart, then zip the "result" folder, send it and tell us what
happened.

You can delete the whole folder afterwards.
