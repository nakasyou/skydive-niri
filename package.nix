{
  lib,
  stdenv,
  stdenvNoCC,
  bun,
  makeBinaryWrapper,
  pkg-config,
  gnumake,
  gettext,
  wayland-scanner,
  glib,
  json_c,
  pipewire,
  libei,
  libdrm,
  systemd,
  wayland,
  libxkbcommon,
  libx11,
  libxext,
  libxtst,
  libxi,
  libxrandr,
  x264,
  ffmpeg,
  cairo,
  pango,
  pulseaudio,
}:
let
  packageJson = lib.importJSON ./package.json;
  pname = packageJson.name;
  version = "0-unstable";

  src = lib.fileset.toSource {
    root = ./.;
    fileset = lib.fileset.unions [
      ./package.json
      ./bun.lock
      ./src
      ./native
      ./gnome
      ./po
    ];
  };

  # bun2nix does not support bun.lock lockfileVersion 2 yet, so the
  # dependencies are fetched as a fixed-output derivation instead.
  # Update the hash whenever bun.lock changes.
  node_modules = stdenvNoCC.mkDerivation {
    pname = "${pname}-node_modules";
    inherit version;
    src = lib.fileset.toSource {
      root = ./.;
      fileset = lib.fileset.unions [
        ./package.json
        ./bun.lock
      ];
    };

    nativeBuildInputs = [ bun ];
    impureEnvVars = lib.fetchers.proxyImpureEnvVars ++ [
      "GIT_PROXY_COMMAND"
      "SOCKS_SERVER"
    ];

    dontConfigure = true;
    buildPhase = ''
      runHook preBuild
      export HOME=$TMPDIR
      bun install --frozen-lockfile --production --omit=peer --ignore-scripts --no-progress
      runHook postBuild
    '';
    installPhase = ''
      runHook preInstall
      cp -r node_modules $out
      runHook postInstall
    '';
    dontFixup = true;

    outputHash = "sha256-cMxby+Mld6rsv55NJQiULP0hn20NGxm5tjR95OUkqxk=";
    outputHashAlgo = "sha256";
    outputHashMode = "recursive";
  };

  runtimePath = lib.makeBinPath [
    ffmpeg
    pipewire
    pulseaudio
  ];
in
stdenv.mkDerivation {
  inherit pname version src;

  nativeBuildInputs = [
    pkg-config
    gnumake
    gettext
    wayland-scanner
    makeBinaryWrapper
  ];

  buildInputs = [
    glib
    json_c
    pipewire
    libei
    libdrm
    systemd
    wayland
    libxkbcommon
    libx11
    libxext
    libxtst
    libxi
    libxrandr
    x264
    ffmpeg
    cairo
    pango
  ];

  buildPhase = ''
    runHook preBuild
    make -C native/desktop -j$NIX_BUILD_CORES
    make -C native/overlay
    runHook postBuild
  '';

  # The runtime resolves native/, gnome/ and locale/ relative to src/,
  # so the source layout is kept as-is under share/.
  installPhase = ''
    runHook preInstall

    share=$out/share/${pname}
    mkdir -p $share/native/desktop $share/native/overlay $out/bin
    cp -r src gnome locale package.json $share/
    cp native/desktop/skydive-native $share/native/desktop/
    cp native/overlay/skydive-ui $share/native/overlay/
    ln -s ${node_modules} $share/node_modules

    makeWrapper ${lib.getExe bun} $out/bin/${pname} \
      --add-flags "run $share/src/main.ts" \
      --prefix PATH : ${runtimePath}

    runHook postInstall
  '';

  passthru = { inherit node_modules; };

  meta = {
    description = "Unofficial Linux client for OpenAI Skydive";
    homepage = "https://github.com/nakasyou/skydive-niri-and-not-niri";
    license = lib.getLicenseFromSpdxId packageJson.license;
    mainProgram = pname;
    platforms = import ./nix/systems.nix;
  };
}
