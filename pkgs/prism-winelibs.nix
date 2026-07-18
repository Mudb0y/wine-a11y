# Prism's Wine bridge libraries (github.com/ethindp/prism, MPL-2.0):
# winelib DLLs that let Windows code under Wine speak through native Linux
# backends — Orca's D-Bus remote controller (Orca 49+) and speech-dispatcher.
# Consumed by wine-a11y, which dlopens them from this package's wine/ dir.
{ lib
, stdenv
, fetchFromGitHub
, cmake
, ninja
, pkg-config
, glib
, speechd
, wine
}:

stdenv.mkDerivation (finalAttrs: {
  pname = "prism-winelibs";
  version = "0.17.2";

  src = fetchFromGitHub {
    owner = "ethindp";
    repo = "prism";
    tag = "v${finalAttrs.version}";
    hash = "sha256-AWioi1ggn24F5nYUPZNMwF260ktl+HI2JaGnBuxvaD8=";
  };

  # The winelibs are a standalone CMake project inside the repo; the
  # toolchain file (winegcc/wineg++) lives one level up.
  sourceRoot = "${finalAttrs.src.name}/winelibs";

  nativeBuildInputs = [ cmake ninja pkg-config wine ];
  buildInputs = [ glib speechd ];

  preConfigure = ''
    cmakeFlagsArray+=("-DCMAKE_TOOLCHAIN_FILE=$PWD/../cmake/winelib-toolchain.cmake")
  '';

  # Sanity-check both bridges built; a missing pkg-config dep silently
  # skips its bridge instead of failing.
  postInstall = ''
    test -f $out/wine/prism_orca_bridge.dll.so
    test -f $out/wine/prism_speech_dispatcher_bridge.dll.so
  '';

  meta = {
    description = "Prism speech-library Wine bridges (Orca D-Bus + speech-dispatcher)";
    homepage = "https://github.com/ethindp/prism";
    license = lib.licenses.mpl20;
    platforms = [ "x86_64-linux" ];
  };
})
