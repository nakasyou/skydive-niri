{
  description = "Unofficial Linux client for OpenAI Skydive";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixpkgs-unstable";
  };

  outputs =
    { nixpkgs, ... }:
    let
      inherit (nixpkgs) lib;

      forAllSystems = lib.genAttrs (import ./nix/systems.nix);

      packages = forAllSystems (
        system:
        let
          skydive-niri = nixpkgs.legacyPackages.${system}.callPackage ./package.nix { };
        in
        {
          inherit skydive-niri;
          default = skydive-niri;
        }
      );
    in
    {
      inherit packages;

      formatter = forAllSystems (system: nixpkgs.legacyPackages.${system}.nixfmt-tree);

      checks = forAllSystems (system: {
        build = packages.${system}.skydive-niri;
      });

      devShells = forAllSystems (
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
        in
        {
          default = pkgs.mkShell {
            inputsFrom = [ packages.${system}.skydive-niri ];
            packages = [
              pkgs.bun
              pkgs.ffmpeg
              pkgs.pipewire
              pkgs.pulseaudio
            ];

            shellHook = ''
              # Install dependencies only if node_modules is missing or older
              # than the lockfile
              if [ ! -d node_modules ] || [ bun.lock -nt node_modules ]; then
                echo "📦 Installing dependencies..."
                bun install --frozen-lockfile
              fi
            '';
          };
        }
      );
    };
}
