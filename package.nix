{
  lib,
  stdenv,
  fetchFromGitHub,
  cmake,
  ninja,
  pkg-config,
  gettext,
  wayland-scanner,
  wrapGAppsHook3,
  boost,
  libdatachannel,
  sqlite,
  zlib,
  glib,
  pipewire,
  libei,
  libdrm,
  systemd,
  wayland,
  libxkbcommon,
  libx11,
  libxext,
  libxcb,
  libxrandr,
  x264,
  ffmpeg,
  libportal,
  gtk3,
  gtk-layer-shell,
  libsoup_3,
  gst_all_1,
  readline,
  double-conversion,
}:
let
  # The locked nixpkgs ships 0.9.1, which lacks the required portal APIs.
  portal =
    if lib.versionAtLeast libportal.version "0.11" then
      libportal
    else
      libportal.overrideAttrs (
        final: _: {
          version = "0.11.0";
          src = fetchFromGitHub {
            owner = "flatpak";
            repo = "libportal";
            rev = final.version;
            hash = "sha256-9p1YniRgPxHGaV8hRwIyYaIrXDcXboq3kKHZ6xrJn70=";
          };
          patches = [ ];
        }
      );
in
stdenv.mkDerivation {
  pname = "skydive-linux";
  version = "0-unstable";

  src = lib.fileset.toSource {
    root = ./.;
    fileset = lib.fileset.unions [
      ./CMakeLists.txt
      ./src
      ./gnome
      ./po
    ];
  };

  nativeBuildInputs = [
    cmake
    ninja
    pkg-config
    gettext
    wayland-scanner
    wrapGAppsHook3
  ];

  buildInputs = [
    boost
    libdatachannel
    sqlite
    zlib
    glib
    pipewire
    libei
    libdrm
    systemd
    wayland
    libxkbcommon
    libx11
    libxext
    libxcb
    libxrandr
    x264
    ffmpeg
    portal
    gtk3
    gtk-layer-shell
    libsoup_3
    gst_all_1.gstreamer
    gst_all_1.gst-plugins-base
    gst_all_1.gst-plugins-good
    readline
    double-conversion
  ];

  cmakeFlags = [
    "-DBUILD_TESTING=OFF"
    "-DBUILD_SHARED_LIBS=OFF"
  ];

  installPhase = ''
    runHook preInstall
    install -Dm755 skydive-linux "$out/bin/skydive-linux"
    # The overlay looks for locale/ beside the executable.
    cp -r locale "$out/bin/"
    cmake --build . --target gnome
    mkdir -p "$out/share/gnome-shell/extensions"
    cp -r sdn-controls@local "$out/share/gnome-shell/extensions/"
    runHook postInstall
  '';

  meta = {
    description = "Unofficial Linux client for OpenAI Skydive";
    homepage = "https://github.com/nakasyou/skydive-niri-and-not-niri";
    license = lib.licenses.mit;
    mainProgram = "skydive-linux";
    platforms = import ./nix/systems.nix;
  };
}
