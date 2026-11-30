{
  pkgs,
  nixpkgs,
  cloud-hypervisor,
  cloud-hypervisor-prev,
  cloud-hypervisor-tdx,
  edk2-src,
  libvirt,
  libvirt-prev,
}:
# Shared flake outputs for the NixOS test environment. The root flake imports
# this file and combines the exported attrsets with its own outputs as needed.
# The exported attrsets mirror the usual attrsets of a flake.
let
  src = ./.;

  # Debug optimized Cloud Hypervisor build, suited for quicker rebuilds
  # with reasonable good performance.
  toDebugOptimizedChv =
    drv:
    drv.overrideAttrs (old: {
      env = (old.env or { }) // {
        CARGO_PROFILE_RELEASE_DEBUG_ASSERTIONS = "true";
        CARGO_PROFILE_RELEASE_OPT_LEVEL = 2;
        CARGO_PROFILE_RELEASE_OVERFLOW_CHECKS = "true";
        CARGO_PROFILE_RELEASE_LTO = "thin";
      };
    });

  # The nixos python test-driver is currently not exported, but we require it
  # for our test helper lib to get all required type information.
  nixos-test-driver =
    pkgs.python3Packages.callPackage "${pkgs.path}/nixos/lib/test-driver/default.nix"
      { };

  test-helper = pkgs.callPackage ./test_helper.nix {
    inherit nixos-test-driver;
    inherit (pkgs.python3Packages) buildPythonPackage setuptools;
  };

  chv-ovmf = pkgs.lib.pipe pkgs.OVMF-cloud-hypervisor [
    # Set to `true` to enable debug logging in OVMF.
    # Enabling debug logging may require more memory to boot successfully.
    # More detailed debug information can be enabled by setting the
    # `DEBUG_PRINT_ERROR_LEVEL` bit mask accordingly and adding patches.
    # See https://github.com/scholzp/edk2-overlay for more information.
    (drv: drv.override { debug = false; })
    (
      drv:
      drv.overrideAttrs {
        version = "cbs";
        src = edk2-src;
        # Add custom EDK2 patches here:
        patches = [ ];
      }
    )
  ];

  tdxPkg = cloud-hypervisor-tdx.packages."x86_64-linux".default;

  # Add `tdx` to the `--features kvm` flag hardcoded in chv.nix. The assert catches a changed input.
  cloud-hypervisor-tdx-pkg = toDebugOptimizedChv (
    assert pkgs.lib.hasInfix "--features kvm" tdxPkg.buildPhase;
    tdxPkg.overrideAttrs (oldAttrs: {
      name = "cloud-hypervisor-tdx";
      buildPhase =
        pkgs.lib.replaceStrings [ "--features kvm" ] [ "--features kvm,tdx" ]
          oldAttrs.buildPhase;
    })
  );

  testPkgs = pkgs.appendOverlays [
    (_: prev: {
      cloud-hypervisor = toDebugOptimizedChv cloud-hypervisor.packages."x86_64-linux".default;
      cloud-hypervisor-prev = toDebugOptimizedChv cloud-hypervisor-prev.packages."x86_64-linux".default;
      inherit libvirt libvirt-prev test-helper;
      python3Packages = prev.python3Packages.overrideScope (
        _: _: {
          inherit test-helper;
        }
      );
    })
  ];

  mkNixosImage =
    {
      tdxGuest ? false,
    }:
    let
      nixos-system = pkgs.callPackage ./images/nixos-image.nix {
        inherit nixpkgs chv-ovmf tdxGuest;
      };
      iso = nixos-system.config.system.build.isoImage;
    in
    pkgs.runCommand "nixos${if tdxGuest then "-tdx" else ""}.iso"
      {
        nativeBuildInputs = [ pkgs.coreutils ];
      }
      ''
        # The image has a non deterministic name, so we make it
        # deterministic.
        cp ${iso}/iso/*.iso $out
      '';

  nixos-image = mkNixosImage { };
  nixos-tdx-image = mkNixosImage { tdxGuest = true; };

  checks."x86_64-linux" =
    let
      fs = pkgs.lib.fileset;
      cleanSrc = fs.toSource {
        root = src;
        fileset = fs.gitTracked src;
      };
      deadnix =
        pkgs.runCommand "deadnix"
          {
            nativeBuildInputs = [ pkgs.deadnix ];
          }
          ''
            deadnix -L ${cleanSrc} --fail
            mkdir $out
          '';
      pythonFormat =
        pkgs.runCommand "python-format"
          {
            nativeBuildInputs = with pkgs; [ ruff ];
          }
          ''
            cp -r ${cleanSrc}/. .
            ruff format --check .
            mkdir $out
          '';
      pythonLint =
        pkgs.runCommand "python-lint"
          {
            nativeBuildInputs = with pkgs; [ ruff ];
          }
          ''
            cp -r ${cleanSrc}/. .
            ruff check ${cleanSrc}/test_helper
            ruff check ${cleanSrc}/tests
            mkdir $out
          '';
      pythonTypes =
        pkgs.runCommand "python-types"
          {
            nativeBuildInputs = with pkgs; [
              pyright
              test-helper
            ];
          }
          ''
            pyright ${cleanSrc}/tests
            mkdir $out
          '';
      typos =
        pkgs.runCommand "spellcheck"
          {
            nativeBuildInputs = [ pkgs.typos ];
          }
          ''
            # By cd'ing first, we prevent that typos complains about
            # weird path names (Nix store).
            cd ${cleanSrc}
            typos .
            mkdir $out
          '';
      all = pkgs.symlinkJoin {
        name = "combined-checks";
        paths = [
          deadnix
          pythonFormat
          pythonLint
          typos
        ];
      };
    in
    {
      inherit
        all
        deadnix
        pythonFormat
        pythonLint
        pythonTypes
        typos
        ;
      default = all;
    };

  devShells."x86_64-linux".default = pkgs.mkShellNoCC {
    inputsFrom = builtins.attrValues checks."x86_64-linux";
    packages = with pkgs; [
      gitlint
    ];
    shellHook =
      # We need our `test_helper` Python library for the NixOS integration
      # tests, which are Python projects themselves. For this reason, we
      # assemble a Python toolchain that includes this package. We however
      # also want full convenience for local development flows.
      #
      # The very same Nix Python toolchain is also used by the Nix
      # development shell. When developers run `nix run #<test>.driver`,
      # the Python process executes in the host environment of the caller
      # and resolves modules via `PYTHONPATH` - from the caller who might
      # have opened a Nix development shell. In that situation,
      # `test_helper` will be imported from the likely outdated location
      # in PYTHONPATH rather than from the local (potentially modified)
      # files.
      #
      # This results in a confusing and very poor developer experience
      # where an outdated version of `test_helper` is used even though
      # local changes exist. To ensure the local version always takes
      # precedence, we explicitly prepend the local path to `PYTHONPATH`.
      ''
        export PYTHONPATH=$PWD/test_helper/test_helper:$PYTHONPATH
        export PYTHONUNBUFFERED=1
      '';
  };

  packages."x86_64-linux" = {
    # Export of the overlay'ed package
    inherit (testPkgs)
      cloud-hypervisor
      cloud-hypervisor-prev
      libvirt
      libvirt-prev
      ;
    inherit nixos-image nixos-tdx-image;
    cloud-hypervisor-tdx = cloud-hypervisor-tdx-pkg;
    chv-ovmf = pkgs.runCommand "OVMF-CLOUHDHV.fd" { } ''
      cp ${chv-ovmf.fd}/FV/CLOUDHV.fd $out
    '';
  };

  tests."x86_64-linux" = import (src + "/tests/default.nix") {
    inherit
      nixos-image
      nixos-tdx-image
      chv-ovmf
      nixos-test-driver
      ;
    cloud-hypervisor-tdx = cloud-hypervisor-tdx-pkg;
    pkgs = testPkgs;
  };
in
{
  inherit
    checks
    devShells
    packages
    tests
    ;
}
