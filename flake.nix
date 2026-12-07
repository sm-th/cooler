{
  description = "ESP32 AC thermostat (PlatformIO)";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixpkgs-unstable";

  outputs = { nixpkgs, ... }:
    let
      systems = [ "aarch64-darwin" "x86_64-darwin" "x86_64-linux" "aarch64-linux" ];
      forAll = f: nixpkgs.lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});
    in {
      devShells = forAll (pkgs: {
        default = pkgs.mkShell {
          packages = [
            # Linux needs the FHS wrapper so toolchains downloaded by PlatformIO can run.
            (if pkgs.stdenv.hostPlatform.isLinux then pkgs.platformio else pkgs.platformio-core)
            pkgs.esptool
            (pkgs.python3.withPackages (ps: [ ps.pyserial ]))
          ];
        };
      });
    };
}
