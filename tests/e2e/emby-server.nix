# The pinned Emby Server the real-server suites start, from the official
# Linux package. It carries its own loader, libraries and FFmpeg and runs
# unpatched, so this only unpacks it and adds a launcher. No Emby Premiere
# key is used anywhere.
#
#   nix build --no-link --print-out-paths --file tests/e2e/emby-server.nix
#
# The suites take "$out/bin/emby-server" as --emby-bin, pass it
# -programdata and run it in a network namespace whose only interface is
# loopback (tests/e2e/emby_server.py).
{ pkgs ? (builtins.getFlake "github:NixOS/nixpkgs/0bb8272318b4ca41bf0edc6224df3e3e3046b70d").legacyPackages.x86_64-linux }:

pkgs.stdenvNoCC.mkDerivation rec {
  pname = "emby-server";
  version = "4.10.2.0";
  src = pkgs.fetchurl {
    url = "https://github.com/MediaBrowser/Emby.Releases/releases/download/${version}/emby-server-deb_${version}_amd64.deb";
    hash = "sha256-gMhmb8b2FDVYwjXFeTIYmj8LP4mbRFGfxGId196hbjI=";
  };
  nativeBuildInputs = [ pkgs.dpkg ];
  unpackPhase = "dpkg-deb --fsys-tarfile $src | tar -x ./opt/emby-server";
  dontConfigure = true;
  dontBuild = true;
  # The executables name their bundled loader by a path relative to the
  # package root, which is why the launcher changes into it first.
  dontFixup = true;
  installPhase = ''
    mkdir -p $out/bin
    mv opt/emby-server $out/emby-server
    app=$out/emby-server
    cat > $out/bin/emby-server <<EOF
    #!${pkgs.runtimeShell}
    export FONTCONFIG_PATH=$app/etc/fonts
    export SSL_CERT_FILE=$app/etc/ssl/certs/ca-certificates.crt
    export PCI_IDS_PATH=$app/share/hwdata/pci.ids
    export AMDGPU_IDS_PATH=$app/share/libdrm/amdgpu.ids
    cd $app || exit 1
    exec ./system/EmbyServer -ffdetect $app/bin/ffdetect -ffmpeg $app/bin/ffmpeg -ffprobe $app/bin/ffprobe "\$@"
    EOF
    chmod +x $out/bin/emby-server
  '';
  meta.platforms = [ "x86_64-linux" ];
}
