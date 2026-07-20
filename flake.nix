{
  description = "rtlquery — RTL source qualification tool (drives verilator & yosys)";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" "x86_64-darwin" "aarch64-darwin" ];
      forAllSystems = f:
        nixpkgs.lib.genAttrs systems (system: f {
          inherit system;
          pkgs = import nixpkgs { inherit system; };
        });
    in
    {
      packages = forAllSystems ({ pkgs, ... }: rec {
        rtlquery = pkgs.stdenv.mkDerivation {
          pname = "rtlquery";
          version = "0.1.0";
          src = self;

          nativeBuildInputs = with pkgs; [ cmake ninja makeWrapper ];

          postFixup = ''
            wrapProgram $out/bin/rtlq \
              --prefix PATH : ${pkgs.lib.makeBinPath (with pkgs; [ verilator yosys gnumake stdenv.cc ])}
          '';

          meta = with pkgs.lib; {
            description = "RTL source qualification tool";
            platforms = platforms.unix;
            mainProgram = "rtlq";
          };
        };

        default = rtlquery;
      });

      devShells = forAllSystems ({ pkgs, ... }: {
        default = pkgs.mkShell {
          packages = with pkgs; [
            cmake
            ninja
            clang-tools
            verilator
            yosys
          ] ++ lib.optionals stdenv.isLinux [
            gdb
          ];

          shellHook = ''
            echo "rtlquery dev shell"
            echo "  configure: cmake -G Ninja -S . -B build"
            echo "  build:     cmake --build build"
            echo "  qualify:   ./build/rtlq <submission-dir> --queue-qualify"
            echo "  dev match: ./build/rtlq --match <file.sv> --seeds 101..120"
            export CMAKE_EXPORT_COMPILE_COMMANDS=ON
          '';
        };
      });
    };
}
