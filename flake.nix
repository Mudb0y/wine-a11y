{
  description = "Wine accessibility stack for NixOS: an NVDA controller endpoint plus a screen reader inside every Wine prefix, speaking through prism to Orca or speech-dispatcher";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      overlay = final: prev: {
        # Prism's winelib speech bridges (Orca D-Bus + speech-dispatcher).
        # Built with the unpatched wine (same winegcc/widl) so iterating on
        # them doesn't wait for the from-source wine build below.
        prism-winelibs = final.callPackage ./pkgs/prism-winelibs.nix {
          wine = prev.wineWow64Packages.full;
        };

        # The accessibility stack itself: one process per prefix serving the
        # NVDA endpoint (for self-voicing apps/games) and screen-reading
        # generic GUIs.
        wine-a11y = final.callPackage ./pkgs/wine-a11y {
          wine = prev.wineWow64Packages.full;
        };

        # Wine with wine-a11y autostarted in every prefix. The wine.inf
        # service points at /run/current-system — no store path baked into
        # the prefix, so it survives generation switches. Costs a from-source
        # wine build (roughly an hour; wine is a leaf package, nothing else
        # rebuilds because of it).
        wineWow64Packages = prev.wineWow64Packages // {
          full = prev.wineWow64Packages.full.overrideAttrs (old: {
            patches = (old.patches or [ ]) ++ [
              ./patches/0001-autostart-wine-a11y.patch
              # Launch wine-a11y from wineboot before the prefix-init
              # dialogs, so the "please wait" window and Mono/Gecko prompts
              # speak on a fresh or updated prefix (the service can't — it
              # isn't registered yet at that point).
              ./patches/0002-wineboot-launch-wine-a11y.patch
            ];
          });
        };
      };
    in
    {
      overlays.default = overlay;

      # Applies the overlay and installs wine-a11y system-wide. The install
      # is not optional decoration: the patched wine.inf starts the fixed
      # path /run/current-system/sw/bin/wine-a11y-launcher, which only
      # exists if wine-a11y is in environment.systemPackages.
      nixosModules.default = { pkgs, ... }: {
        nixpkgs.overlays = [ overlay ];
        environment.systemPackages = [ pkgs.wine-a11y ];
      };

      packages.x86_64-linux =
        let
          pkgs = import nixpkgs {
            system = "x86_64-linux";
            overlays = [ overlay ];
          };
        in
        {
          default = pkgs.wine-a11y;
          inherit (pkgs) wine-a11y prism-winelibs;
          wine = pkgs.wineWow64Packages.full;
        };
    };
}
