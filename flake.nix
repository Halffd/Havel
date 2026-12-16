{
  description = "Havel - window manager and scripting language, pinned runtime .so closure";

  inputs = {
    # Pinned by flake.lock. Moving the pin is a deliberate act: bump
    # nixpkgs, then rebuild and re-run the packaging smoke checks.
    #
    # git+https (not github:) because the github: fetcher resolves refs
    # through api.github.com, which is rate-limited for anonymous use.
    # shallow=1 keeps the fetch to one branch instead of nixpkgs history.
    nixpkgs.url = "git+https://github.com/NixOS/nixpkgs?ref=nixos-25.11&shallow=1";
  };

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAllSystems = f: nixpkgs.lib.genAttrs systems
        (system: f (import nixpkgs { inherit system; }) system);

      mkHavel = pkgs: extra: pkgs.callPackage ./nix/havel.nix ({
        stdenv = pkgs.llvmPackages.stdenv;
      } // extra);
    in
    {
      packages = forAllSystems (pkgs: _system: rec {
        havel = mkHavel pkgs { };
        havel-headless = mkHavel pkgs {
          enableQt = false;
          enableLLVM = false;
        };
        # Same derivation as havel-headless, named for what it is used for:
        # a fast smoke check of the packaging layout on a machine that
        # cannot afford the LLVM/Qt compile.
        havel-minimal = havel-headless;
        default = havel;
      });

      apps = forAllSystems (pkgs: _system: rec {
        havel = {
          type = "app";
          program = "${self.packages.${pkgs.system}.havel}/bin/havel";
        };
        default = havel;
      });

      devShells = forAllSystems (pkgs: _system: {
        default = pkgs.mkShell {
          inputsFrom = [ self.packages.${pkgs.system}.havel ];
          packages = with pkgs; [ cmake ninja pkg-config clang lld gdb ];
        };
      });

      # `nix flake check` builds every check. The full derivation pulls in
      # LLVM + Qt and takes hours, so the default check is the headless
      # variant: it exercises the whole derivation (configure, bytecode
      # precompile, install layout, autoPatchelf, wrapper) without the GUI
      # toolchain. Building `.#havel` separately covers the full closure.
      checks = forAllSystems (pkgs: _system: {
        inherit (self.packages.${pkgs.system}) havel-minimal;
      });
    };
}
