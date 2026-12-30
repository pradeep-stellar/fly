{
  description = "fly — Pi core in C23 with a native Clay + SDL_GPU GUI";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" "x86_64-darwin" "aarch64-darwin" ];
      forAllSystems = f: nixpkgs.lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});
      ftlcRelease = {
        x86_64-linux = { file = "ftlc-x64-linux"; hash = "sha256-LRDzA+49V8TVZbAsMT0tWFxZ7BYCuD2SvVT8Mpg+arc="; };
        aarch64-linux = { file = "ftlc-a64-linux"; hash = "sha256-yyWKpvDxstEDCf8QQDNmoZVlKnC9lETU6kT6V0IBsps="; };
        aarch64-darwin = { file = "ftlc-a64-macos"; hash = "sha256-lt2UAWoFu47N0DX/KLE4PMPHsmnP+0No90pvpnmWX7k="; };
      };
      mkFtlc = pkgs:
        let spec = ftlcRelease.${pkgs.stdenv.hostPlatform.system} or null;
        in if spec == null then null else pkgs.stdenv.mkDerivation {
          pname = "ftlc";
          version = "0.5.5";
          src = pkgs.fetchurl {
            url = "https://github.com/rysana-os/ftlc/releases/download/0.5.5/${spec.file}";
            inherit (spec) hash;
          };
          dontUnpack = true;
          dontBuild = true;
          installPhase = ''
            install -Dm755 "$src" "$out/bin/ftlc"
          '';
          meta = {
            description = "C23 and C++23 compiler";
            homepage = "https://rysana.com/ftlc";
            mainProgram = "ftlc";
            platforms = builtins.attrNames ftlcRelease;
          };
        };
    in {
      packages = forAllSystems (pkgs: rec {
        ftlc = mkFtlc pkgs;
        fly = pkgs.stdenv.mkDerivation {
          pname = "fly";
          version = "0.1.0";
          src = self;
          nativeBuildInputs = [ pkgs.clang pkgs.gnumake ];
          enableParallelBuilding = false;
          buildPhase = ''
            runHook preBuild
            # ftlc Linux binaries are static, and static glibc cannot load NSS, so DNS fails.
            make build-only FLY_CC=clang
            runHook postBuild
          '';
          installPhase = ''
            runHook preInstall
            install -Dm755 build/fly "$out/bin/fly"
            runHook postInstall
          '';
          meta = {
            description = "Headless fly coding agent";
            homepage = "https://github.com/pradeep-stellar/fly";
            mainProgram = "fly";
            platforms = systems;
          };
        };

        fly-gui = pkgs.stdenv.mkDerivation {
          pname = "fly-gui";
          version = "0.1.0";
          src = self;
          nativeBuildInputs = [ pkgs.clang pkgs.cmake pkgs.gnumake pkgs.pkg-config ]
            ++ pkgs.lib.optional pkgs.stdenv.hostPlatform.isLinux pkgs.autoPatchelfHook;
          buildInputs = pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux (with pkgs; [
            libx11 libxext libxrandr libxcursor libxi libxfixes libxscrnsaver libxinerama
            wayland libxkbcommon libdecor
            libGL libgbm libdrm
            vulkan-loader dbus
          ]);
          enableParallelBuilding = false;
          buildPhase = ''
            runHook preBuild
            make gui
            runHook postBuild
          '';
          installPhase = ''
            runHook preInstall
            install -Dm755 build/fly-gui "$out/bin/fly-gui"
            mkdir -p "$out/vendor/fonts"
            cp vendor/fonts/* "$out/vendor/fonts/"
            runHook postInstall
          '';
          meta = {
            description = "fly graphical workspace";
            homepage = "https://github.com/pradeep-stellar/fly";
            mainProgram = "fly-gui";
            platforms = systems;
          };
        };

        default = fly;
      });

      apps = forAllSystems (pkgs: {
        default = {
          type = "app";
          program = "${self.packages.${pkgs.stdenv.hostPlatform.system}.fly}/bin/fly";
        };
        fly-gui = {
          type = "app";
          program = "${self.packages.${pkgs.stdenv.hostPlatform.system}.fly-gui}/bin/fly-gui";
        };
      });

      devShells = forAllSystems (pkgs: {
        default = pkgs.mkShell {
          packages = [ pkgs.clang pkgs.cmake pkgs.gnumake pkgs.pkg-config ]
            ++ pkgs.lib.optional (mkFtlc pkgs != null) (mkFtlc pkgs)
            ++ pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux (with pkgs; [
              libx11 libxext libxrandr libxcursor libxi libxfixes libxscrnsaver
              wayland libxkbcommon libGL libgbm libdrm vulkan-loader
            ]);
        };
      });
    };
}
