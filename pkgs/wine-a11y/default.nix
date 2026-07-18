# wine-a11y: the Wine accessibility stack — one in-prefix winelib process
# that serves the NVDA controller endpoint (so self-voicing apps and games
# speak with their own unmodified nvdaControllerClient.dll) AND screen-reads
# generic Windows GUIs, both through one shared speech layer (prism -> Orca /
# speech-dispatcher). Merges the former nvda-bridge and wine-reader.
#
# Autostarted as a Wine service via the wine.inf patch (patches/ in this
# repo); the flake's NixOS module puts the launcher on the stable
# /run/current-system path. Run manually for testing: wine wine-a11y.exe.so
#
# The sed below handles two widl-isms in NVDA's IDL: widl has no .acf file
# support, so the per-function explicit_handle attribute moves into the IDL
# itself, and the [callback] method (unsupported by widl) is dropped — we
# never call back into the client.
{ lib
, stdenv
, wine
, prism-winelibs
}:

stdenv.mkDerivation {
  pname = "wine-a11y";
  version = "0.1";

  srcs = [ ./main.c ./bridge.c ./reader.c ./testclient.c ./wine-a11y.h ];
  unpackPhase = ''
    for f in $srcs; do cp $f $(stripHash $f); done
    cp ${prism-winelibs.src}/idl/nvdaController.idl nvdaController.idl.in
  '';

  nativeBuildInputs = [ wine ];

  buildPhase = ''
    runHook preBuild

    sed -e '/\[callback\] error_status_t __stdcall onSsmlMarkReached/d' \
        -e 's/^\tversion(1.0),$/\tversion(1.0),\n\texplicit_handle,/' \
        nvdaController.idl.in > nvdaController.idl
    widl -h -o nvdaController.h nvdaController.idl
    widl -s -o nvdaController_s.c nvdaController.idl
    widl -c -o nvdaController_c.c nvdaController.idl

    # One process: reader (main thread) + NVDA RPC server (worker thread),
    # sharing the speech layer. -ldl for prism's host-side bridge dlopen.
    winegcc -o wine-a11y \
      -DBRIDGE_DIR=\"${prism-winelibs}/wine\" \
      main.c bridge.c reader.c nvdaController_s.c \
      -lrpcrt4 -luser32 -ldl

    # Diagnostic client: drives the NVDA endpoint like a game would.
    winegcc -municode -o wine-a11y-test \
      testclient.c nvdaController_c.c -lrpcrt4 -luser32

    runHook postBuild
  '';

  installPhase = ''
    runHook preInstall
    install -Dm755 wine-a11y.exe.so $out/bin/wine-a11y.exe.so
    install -Dm755 wine-a11y-test.exe.so $out/bin/wine-a11y-test.exe.so

    # Launch vehicle for the wine.inf service / Run entry: Wine's
    # CreateProcess can exec a unix script but not an ELF winelib module.
    # $WINELOADER re-enters the exact wine that booted the prefix.
    printf '#!/bin/sh\nexec "''${WINELOADER:-wine}" %s/bin/wine-a11y.exe.so\n' \
      $out > $out/bin/wine-a11y-launcher
    chmod 755 $out/bin/wine-a11y-launcher
    runHook postInstall
  '';

  meta = {
    description = "Wine accessibility stack: NVDA controller endpoint + screen reader, speaking through prism (Orca/speech-dispatcher)";
    license = lib.licenses.lgpl21Only; # interface definitions from NVDA
    platforms = [ "x86_64-linux" ];
  };
}
