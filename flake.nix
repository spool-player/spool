{
  description = "Spool build environment";
  nixConfig = {
    extra-substituters = [ "https://spool.cachix.org" ];
    extra-trusted-public-keys = [ "spool.cachix.org-1:yx+E3raAGXiyUNoMEscSu9c85b+WbgoV7swqyY8oL6s=" ];
  };


  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    # Nixpkgs 26.11 dropped x86_64-darwin, so Intel macOS builds track the
    # 26.05 darwin branch, which is maintained to the end of 2026.
    nixpkgs-x86-darwin.url = "github:NixOS/nixpkgs/nixpkgs-26.05-darwin";
    libplacebo-src = {
      url = "git+https://github.com/haasn/libplacebo?rev=275f7dea27924cdd34ab2e6c20e448b6bc4fab65&submodules=1";
      flake = false;
    };
    qcoro-src = {
      url = "github:danvratil/qcoro/d1b52b5db2ff9560185c39a4ed9f944dc610c235";
      flake = false;
    };
    mpv-src = {
      url = "git+file:./mpv";
      flake = false;
    };
  };

  outputs = { self, nixpkgs, nixpkgs-x86-darwin, libplacebo-src, qcoro-src, mpv-src, ... }:
    let
      systems = [ "x86_64-linux" "aarch64-darwin" "x86_64-darwin" ];

      androidToolchain = toolchain.android;
      androidSdkArgs = {
        platformVersions = [ androidToolchain.compileSdk ];
        buildToolsVersions = [ androidToolchain.buildTools ];
        includeNDK = true;
        ndkVersions = [ androidToolchain.ndkVersion ];
      };
      androidEnvironment = pkgs:
        let
          # The root nixpkgs input is nixos-unstable. Keep the emulator on
          # that binary-packaged channel rather than following nixpkgs master.
          composition = pkgs.androidenv.composeAndroidPackages androidSdkArgs;
          emulator = pkgs.androidenv.emulateApp {
            name = "spool-android-emulator";
            platformVersion = androidToolchain.compileSdk;
            abiVersion = "x86_64";
            systemImageType = "google_apis";
            configOptions = {
              "hw.keyboard" = "yes";
              "hw.ramSize" = "4096";
              "vm.heapSize" = "512";
            };
            sdkExtraArgs = androidSdkArgs;
            androidEmulatorFlags =
              "-no-window -no-audio -no-boot-anim -no-snapshot -gpu swangle";
          };
          tvEmulator = pkgs.androidenv.emulateApp {
            name = "spool-android-tv-emulator";
            deviceName = "spool-android-tv";
            # The pinned SDK metadata contains this actual Android TV image,
            # including its x86_64 ABI; do not merely toggle the app's TV flag.
            platformVersion = androidToolchain.compileSdk;
            abiVersion = "x86_64";
            systemImageType = "android-tv";
            configOptions = {
              "hw.keyboard" = "yes";
              "hw.dPad" = "yes";
              "hw.touchScreen" = "no";
              "hw.lcd.width" = "1920";
              "hw.lcd.height" = "1080";
              "hw.lcd.density" = "320";
              "hw.ramSize" = "3072";
              "vm.heapSize" = "512";
            };
            sdkExtraArgs = androidSdkArgs;
            androidEmulatorFlags =
              "-no-window -no-audio -no-boot-anim -no-snapshot -gpu swangle -cores 2";
          };
        in {
          sdk = composition.androidsdk;
          inherit emulator tvEmulator;
        };

      # Only Intel macOS needs the older branch; every other system stays on
      # the pin the rest of the project is built and tested against.
      nixpkgsFor = system:
        if system == "x86_64-darwin" then nixpkgs-x86-darwin else nixpkgs;
      # tools/manifests/toolchain.json is the single place the Qt and FFmpeg
      # versions are set. Everything below reads it rather than repeating a
      # version of its own, so no channel can drift a platform off the pin.
      toolchain = builtins.fromJSON (builtins.readFile ./tools/manifests/toolchain.json);
      ffmpegPin = toolchain.ffmpeg;
      # Our own FFmpeg, not the channel's: every system builds the same
      # upstream release regardless of which nixpkgs it came in on.
      spoolFfmpegFor = pkgs:
        let pinned = base: (base.override {
              inherit (ffmpegPin) version;
              # The release tarball the webOS and Android cross builds fetch,
              # rather than the channel's git checkout, so every platform is
              # building the same bytes.
              source = pkgs.fetchurl { inherit (ffmpegPin) url; hash = ffmpegPin.sri; };
            }).overrideAttrs (old: {
              # The pinned release already carries the OpenAPV 1.1 fix that
              # nixpkgs backports to older FFmpeg; applying it again fails.
              patches = builtins.filter
                (patch: !pkgs.lib.hasInfix "openapv-1.1-compat" (toString patch))
                (old.patches or []);
              # FFmpeg 9.1 removed the OpenGL output device and its switch.
              configureFlags = builtins.filter
                (flag: flag != "--enable-opengl" && flag != "--disable-opengl")
                (old.configureFlags or []);
            });
        in
        if pkgs ? ffmpeg_9-full
        then pinned pkgs.ffmpeg_9-full
        # The x86_64-darwin maintenance branch predates FFmpeg 9. Its generic
        # derivation supports newer upstream versions; discard its two obsolete
        # FFmpeg 8 configure switches when building the newer source, and
        # disable lcevcdec because 26.05 ships 4.1.0 while FFmpeg 9.1 needs >= 4.2.
        else (pinned (pkgs.ffmpeg-full.override { withCelt = false; withLcevcdec = false; })).overrideAttrs (old: {
          configureFlags = builtins.filter (flag:
            !builtins.elem flag [ "--disable-libcelt" "--disable-libshaderc" ])
            old.configureFlags;
        });


      libplaceboOverlay = final: prev: {
        spoolLibplacebo = prev.libplacebo.overrideAttrs (_: {
          version = "7.387.0";
          src = libplacebo-src;
          patches = [];
        });
      };

      mesaTestOverlay = final: prev: {
        # Keep Qt/Weston and normal desktop drivers unchanged. Only the
        # explicitly selected isolated CPU test drivers use this WSI fix.
        spoolTestMesa = prev.mesa.overrideAttrs (old: {
          patches = (old.patches or []) ++ [
            ./tools/patches/mesa-wayland-fifo-presentation-clock.patch
          ];
        });
      };

      ffmpegCapabilities =
        builtins.fromJSON (builtins.readFile ./tools/manifests/ffmpeg-capabilities.json);
      ffmpegConfigureFlags = platform:
        let
          enableEach = kind: values: map (value: "--enable-${kind}=${value}") values;
          platformConfig = ffmpegCapabilities.platforms.${platform};
          protocols = ffmpegCapabilities.protocols ++ platformConfig.protocols;
        in
        ffmpegCapabilities.requiredDisableFlags
        ++ ffmpegCapabilities.commonConfigureFlags
        ++ nixpkgs.lib.optional platformConfig.gpl "--enable-gpl"
        ++ platformConfig.configureFlags
        ++ map (library: "--enable-${library}") ffmpegCapabilities.libraries
        ++ enableEach "protocol" protocols
        ++ enableEach "demuxer" ffmpegCapabilities.demuxers
        ++ enableEach "parser" ffmpegCapabilities.parsers
        ++ enableEach "decoder" ffmpegCapabilities.decoders
        ++ enableEach "encoder" ffmpegCapabilities.encoders
        ++ enableEach "filter" ffmpegCapabilities.filters
        ++ enableEach "muxer" ffmpegCapabilities.muxers
        ++ enableEach "bsf" (ffmpegCapabilities.bitstreamFilters ++ (platformConfig.bitstreamFilters or []))
        ++ enableEach "hwaccel" platformConfig.hardwareAccelerators;
      ffmpegSlimOverlay = final: prev:
        let
          platform = if final.stdenv.hostPlatform.isDarwin then "macos" else "linux";
          structuralEnableFlags = [
            "--enable-asm"
            "--enable-fast-unaligned"
            "--enable-hardcoded-tables"
            "--enable-inline-asm"
            "--enable-optimizations"
            "--enable-pic"
            "--enable-pthreads"
            "--enable-rpath"
            "--enable-runtime-cpudetect"
            "--enable-safe-bitstream-reader"
            "--enable-shared"
            "--enable-stripping"
            "--enable-swscale-alpha"
            "--enable-x86asm"
          ];
          keepInheritedFlag = flag:
            !(nixpkgs.lib.hasPrefix "--enable-" flag)
            || builtins.elem flag structuralEnableFlags;
        in {
        # A feature nixpkgs no longer offers is off already; passing its
        # switch anyway would fail evaluation.
        spoolFfmpeg = (let
            base = spoolFfmpegFor prev;
            offered = nixpkgs.lib.functionArgs base.override;
          in base.override (nixpkgs.lib.genAttrs
            (builtins.filter (feature: offered ? ${feature}) ffmpegCapabilities.disabledNixFeatures)
            (_: false))).overrideAttrs (old: {
            doCheck = false;
            configureFlags =
              builtins.filter keepInheritedFlag old.configureFlags
              ++ ffmpegConfigureFlags platform
              # Darwin ld64 emits invalid chained fixups for this FFmpeg build.
              ++ nixpkgs.lib.optionals final.stdenv.hostPlatform.isDarwin [
                "--extra-ldflags=-Wl,-no_fixup_chains"
              ];
            postInstall = (old.postInstall or "") + ''
              mkdir -p "$bin/bin" "$data/share/ffmpeg" "$doc/share/doc/ffmpeg" "$man/share/man"
            '';
          });
      };
      pinnedQtOverlay = final: prev:
        let
          # Intel macOS workflows override the root `nixpkgs` input to
          # `nixpkgs-x86-darwin` (26.05-darwin, Qt 6.11) so `nix develop` can
          # resolve `bashInteractive`. Keep the two Qt 6.12 nixpkgs patches
          # that diverge from 26.05-darwin in-tree so Intel builds never depend
          # on the unstable `nixpkgs` tree remaining unoverridden and always
          # hash identically before and after `--override-input nixpkgs`.
          isOlderQtChannel = prev.qt6.qtbase.version != toolchain.qt.version;
          srcs = builtins.mapAttrs (name: sha256: {
            version = toolchain.qt.version;
            src = final.fetchurl {
              url = "${toolchain.qt.archiveBaseUrl}/${toolchain.qt.series}/${toolchain.qt.version}/submodules/${name}-everywhere-src-${toolchain.qt.version}.tar.xz";
              inherit sha256;
            };
          }) toolchain.qt.sources;
        in {
          qt6 = (prev.qt6.overrideScope (_qtFinal: qtPrev: {
            inherit srcs;
            # qtbase takes its source directly; the other modules use qtModule.
            # nixpkgs-26.05-darwin carries its 6.11 qmlimportscanner and
            # macdeployqt patches, which do not apply to the pinned release;
            # take the consolidated replacement the 6.12 channel ships.
            qtbase = (qtPrev.qtbase.override { inherit (srcs.qtbase) src version; }).overrideAttrs (old: {
              patches = let
                superseded = [ "find-qmlimportscanner.patch" "qmlimportscanner-import-path.patch"
                  "skip-missing-qml-directory.patch" "515cbbacfba9f4259c9c3b0714a31222c2b4c879.diff" ];
                stale = patch: builtins.any (s: final.lib.hasSuffix s (baseNameOf (toString patch))) superseded;
                inherited = old.patches or [];
              in if isOlderQtChannel && builtins.any stale inherited
                then builtins.filter (patch: !stale patch) inherited
                  ++ [ ./tools/patches/qt6-nixpkgs/macdeployqt-fixes.patch ]
                else inherited;
            });
            qtModule = qtPrev.qtModule.override { inherit srcs; };
            qtdeclarative = qtPrev.qtdeclarative.overrideAttrs (old: {
              # The Intel maintenance channel ships 6.11 patches (and may
              # backport fixes already in 6.12). Swap the 6.11
              # use-versioned-import-path patch for the 6.12 version so
              # qqmltypeloader.cpp patches cleanly on x86_64-darwin.
              patches = let
                inherited = builtins.filter (patch:
                  !final.lib.hasSuffix "8a2c82be6ad90e3f2a0760d8bab1e3a8cdb2473a.diff" (toString patch))
                  (old.patches or []);
              in if isOlderQtChannel
                then map (patch:
                  if final.lib.hasSuffix "use-versioned-import-path.patch" (baseNameOf (toString patch))
                  then ./tools/patches/qt6-nixpkgs/use-versioned-import-path.patch
                  else patch) inherited
                else inherited;
            });
          })) // {
            override = prev.qt6.override;
          };
        };

      tailoredQtOverlay = final: prev: {
        spoolQt6 = (prev.qt6.overrideScope (qtFinal: qtPrev: {
          qtbase = (qtPrev.qtbase.override {
            systemdSupport = false;
            withGtk3 = false;
          }).overrideAttrs (old: {
            patches = (old.patches or []) ++ final.lib.optional final.stdenv.hostPlatform.isDarwin
              ./tools/patches/qt-cocoa-pending-fullscreen-state.patch;
            # Both desktop renderers share Qt's Vulkan device with libplacebo;
            # macOS supplies the Vulkan implementation through MoltenVK.
            propagatedBuildInputs = builtins.filter (input:
              input != final.glib
              && input != final.icu
              && input != final.unixodbc
              && input != final.unixodbcDrivers.mariadb
              && input != final.unixodbcDrivers.psql
              && input != final.unixodbcDrivers.sqlite
              && (!final.stdenv.hostPlatform.isLinux || input != final.systemd))
              old.propagatedBuildInputs;
            buildInputs = builtins.filter (input:
              input != final.libmysqlclient
              && input != final.libpq)
              old.buildInputs;
            cmakeFlags = old.cmakeFlags
              ++ final.lib.optional (!(builtins.elem "-DQT_FEATURE_vulkan=ON" old.cmakeFlags))
                "-DQT_FEATURE_vulkan=ON"
              ++ [
                "-DQT_FEATURE_glib=OFF"
                "-DQT_FEATURE_icu=OFF"
                "-DQT_FEATURE_sql_mysql=OFF"
                "-DQT_FEATURE_sql_odbc=OFF"
                "-DQT_FEATURE_sql_psql=OFF"
              ];
            postFixup = builtins.replaceStrings [
              ''patchelf --add-rpath "${final.libmysqlclient}/lib/mariadb" $out/lib/qt-6/plugins/sqldrivers/libqsqlmysql.so''
            ] [ "" ] (old.postFixup or "");
          });
          qtdeclarative = qtPrev.qtdeclarative.overrideAttrs (old: {
            # The channel explicitly names its untailored host qsb. Use this
            # scope's tool so building QML does not build a second native Qt.
            cmakeFlags = builtins.filter (flag:
              !final.lib.hasPrefix "-DQt6ShaderToolsTools_DIR=" flag) old.cmakeFlags
              ++ [ "-DQt6ShaderToolsTools_DIR=${qtFinal.qtshadertools}/lib/cmake/Qt6ShaderToolsTools" ];
          });
        })) // {
          # pythonPackages.qt6 expects this secondary package scope.
          override = prev.qt6.override;
        };
      };


      qcoroOverlay = final: prev: {
        spoolQcoro = (prev.qt6Packages.qcoro.override {
          qtbase = final.spoolQt6.qtbase;
          qtwebsockets = final.spoolQt6.qtwebsockets;
          wrapQtAppsHook = final.spoolQt6.wrapQtAppsHook;
        }).overrideAttrs (old: {
          version = "0.13.0";
          src = qcoro-src;

          meta = old.meta // {
            platforms = old.meta.platforms ++ final.lib.platforms.darwin;
          };
        });
      };
      cacheDependencyOverlay = final: prev: {
        # Keep cached releases on the same vulnerability-fixed FFmpeg major.
        spoolFfmpeg = (spoolFfmpegFor prev).overrideAttrs (_: { doCheck = false; });
      };

      forAllSystems = f:
        nixpkgs.lib.genAttrs systems (system:
          f (import (nixpkgsFor system) {
            inherit system;
            config = {
              allowUnfree = true;
              android_sdk.accept_license = true;
            };
            overlays = [ pinnedQtOverlay libplaceboOverlay mesaTestOverlay ffmpegSlimOverlay tailoredQtOverlay qcoroOverlay ];
          }));
      # Native artifacts use a tailored Qt without ICU, foreign SQL drivers
      # or GTK. Release jobs retain the full build closure in GitHub
      # Actions; Cachix receives only the runtime and development outputs that
      # keep `nix run` from compiling Qt.
      cachePkgsFor = system:
        import (nixpkgsFor system) {
          inherit system;
          config.allowUnfree = true;
          overlays = [ pinnedQtOverlay libplaceboOverlay mesaTestOverlay tailoredQtOverlay qcoroOverlay cacheDependencyOverlay ];
        };



      # Shared build/media dependencies. Intentionally contains no qt6.* packages.
      # The Qt source build must not see nixpkgs Qt through CMAKE_PREFIX_PATH.
      basePackages = pkgs: with pkgs; [
        autoconf
        automake
        bashInteractive
        bison
        cacert
        ccache
        cmake
        curl
        expat
        spoolFfmpeg
        file
        findutils
        flex
        fontconfig
        freetype
        git
        gnumake
        imagemagick
        jq
        lcms2
        libarchive
        libass
        libbluray
        libffi
        spoolLibplacebo
        libtool
        libuchardet
        libxkbcommon
        lua5_2
        luajit
        meson
        mujs
        ninja
        nodejs_22
        patchelf
        pcre2
        perl
        pkg-config
        python3
        rubberband
        rustup
        unzip
        # mpv's Vulkan feature needs the headers and a loader to link against.
        # The driver is the user's, found through the loader at runtime.
        vulkan-headers
        vulkan-loader
        which
        zlib
        zip
      ];

      dwarfsTools = pkgs: pkgs.stdenvNoCC.mkDerivation {
        pname = "dwarfs-tools";
        version = "0.14.0";
        src = pkgs.fetchurl {
          url = "https://github.com/mhx/dwarfs/releases/download/v0.14.0/dwarfs-0.14.0-Linux-x86_64.tar.xz";
          hash = "sha256-KyU67IIkNDenkT6Kh4lE2Wp6swijhh1ZzkGqoV4UCa0=";
        };
        dontBuild = true;
        installPhase = ''
          runHook preInstall
          mkdir -p "$out"
          cp -R bin share sbin "$out/"
          runHook postInstall
        '';
      };
      zstdSource = pkgs:
        let
          pin = (builtins.fromJSON (builtins.readFile ./tools/manifests/android-third-party.json)).sources.zstd;
          archive = pkgs.fetchurl { inherit (pin) url sha256; };
        in pkgs.runCommand "spool-zstd-${pin.version}-source" {} ''
          mkdir -p "$out"
          tar -xzf "${archive}" --strip-components=1 -C "$out"
        '';


      sourceLinuxPackages = pkgs: with pkgs; [
        alsa-lib
        appimage-run
        (dwarfsTools pkgs)
        expat
        libICE
        libdrm
        libpulseaudio
        libsecret
        libGL
        libSM
        libva
        libvdpau
        libx11
        libxext
        libxpresent
        libxrandr
        libxscrnsaver
        mesa
        nv-codec-headers-11
        pipewire
        shaderc
        squashfsTools
        spirv-cross
        wayland
        # Executed during native client builds, not a target Wayland binary.
        buildPackages.wayland-scanner
        wayland-protocols
        zimg
      ];

      darwinPackages = pkgs: with pkgs; [
        apple-sdk_15
        create-dmg
        libiconvReal
        moltenvk
        vulkan-headers
        vulkan-loader
      ];
      # Native release builds do not need the webOS Qt toolchain, JavaScript
      # interpreter, Rust, AppImage emulation or debugger stack. libmpv still
      # enables Lua scripting on Linux and macOS.
      nativeBasePackages = pkgs: with pkgs; [
        bashInteractive
        binutils
        cacert
        ccache
        cmake
        curl
        spoolFfmpeg
        file
        findutils
        fontconfig
        freetype
        git
        gnumake
        imagemagick
        jq
        lcms2
        libarchive
        libass
        libbluray
        libffi
        spoolLibplacebo
        libuchardet
        libxkbcommon
        lua5_2
        meson
        ninja
        patchelf
        pcre2
        perl
        pkg-config
        python3
        # The slim playback closure deliberately has no ffmpeg CLI/encoders;
        # app-journey creates its finite FFV1 fixture with the full pinned CLI.
        (lib.getBin (spoolFfmpegFor pkgs))
        tesseract
        rubberband
        unzip
        which
        zlib
        zip
      ];

      nativeLinuxPackages = pkgs:
        (builtins.filter (package: package != pkgs.appimage-run)
          (sourceLinuxPackages pkgs))
        # zstd compresses the portable Linux tarball; see
        # tools/package-linux-bundle.sh.
        ++ [
          pkgs.elfutils pkgs.vulkan-loader pkgs.zstd
          # Isolated test displays exercise the real Qt/libmpv GPU paths.
          pkgs.weston pkgs.xorg-server pkgs.xdotool pkgs.dbus
          # Checks the desktop entry.
          pkgs.desktop-file-utils
        ];


      qmlToolWrappers = pkgs: qt:
        pkgs.runCommand "qt-qml-tool-wrappers" { nativeBuildInputs = [ pkgs.makeWrapper ]; } ''
          mkdir -p "$out/bin"
          qml_import_path="${qt.qtdeclarative}/lib/qt-6/qml"
          makeWrapper ${qt.qtdeclarative}/bin/qmllint "$out/bin/qmllint" \
            --prefix QML2_IMPORT_PATH : "$qml_import_path"
          makeWrapper ${qt.qtdeclarative}/bin/qmlformat "$out/bin/qmlformat" \
            --prefix QML2_IMPORT_PATH : "$qml_import_path"
          makeWrapper ${qt.qtdeclarative}/libexec/qmlcachegen "$out/bin/qmlcachegen" \
            --prefix QML2_IMPORT_PATH : "$qml_import_path"
        '';

      # Shell used by tools/webos-native/build-qt6.sh. No nixpkgs Qt here.
      sourceBuildPackages = pkgs:
        basePackages pkgs
        ++ pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux (sourceLinuxPackages pkgs)
        ++ pkgs.lib.optionals pkgs.stdenv.hostPlatform.isDarwin (darwinPackages pkgs);

      # Shell used by local native Linux app builds / nix run. This may use
      # nixpkgs Qt, but the Qt source-build script should not be run from it.
      nativePackages = pkgs:
        nativeBasePackages pkgs
        ++ pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux (nativeLinuxPackages pkgs)
        ++ pkgs.lib.optionals pkgs.stdenv.hostPlatform.isDarwin (darwinPackages pkgs)
        ++ (with pkgs; [
          spoolQt6.qtbase
          spoolQt6.qtdeclarative
          spoolQt6.qtimageformats
          spoolQt6.qtsvg
          spoolQcoro
          spoolQt6.qttools
          spoolQt6.qtwebsockets
          spoolQt6.qtshadertools
          (qmlToolWrappers pkgs pkgs.spoolQt6)
        ])
        ++ pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux (with pkgs; [
          spoolQt6.qtwayland
        ]);

      nativeQtPackages = pkgs:
        (with pkgs; [
          spoolQt6.qtbase
          spoolQt6.qtdeclarative
          spoolQt6.qtimageformats
          spoolQt6.qtsvg
          spoolQt6.qtshadertools
          spoolQt6.qtwebsockets
        ])
        ++ pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux (with pkgs; [
          spoolQt6.qtwayland
        ]);

      nativeRuntimePackages = pkgs:
        nativeQtPackages pkgs
        ++ pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux (nativeLinuxPackages pkgs);

      gitHooksShellHook = ''
        repo_root="$(git rev-parse --show-toplevel 2>/dev/null || true)"
        if [ -n "$repo_root" ] && [ -x "$repo_root/tools/install-git-hooks.sh" ]; then
          "$repo_root/tools/install-git-hooks.sh"
        fi
        unset repo_root
      '';

      # Matches setup_native_ccache in tools/lib/build-common.sh. CCACHE_DIR is
      # exported so that ccache reads that cache's own ccache.conf, where the
      # size limit lives, rather than ~/.config/ccache/ccache.conf. Outside CI,
      # downloads go to one directory for every worktree as well.
      ccacheShellHook = ''
        ccache_root="$(git rev-parse --show-toplevel 2>/dev/null || true)"
        if [ -n "$ccache_root" ]; then
          export CCACHE_BASEDIR="''${CCACHE_BASEDIR:-$ccache_root}"
        fi
        export CCACHE_NOHASHDIR="''${CCACHE_NOHASHDIR:-1}"
        case "''${CI:-}" in
          true|1)
            export CCACHE_SLOPPINESS="''${CCACHE_SLOPPINESS:-time_macros,file_macro}"
            ;;
          *)
            export CCACHE_SLOPPINESS="''${CCACHE_SLOPPINESS:-include_file_ctime,include_file_mtime,pch_defines,time_macros,file_macro}"
            export CCACHE_DIR="''${CCACHE_DIR:-''${XDG_CACHE_HOME:-$HOME/.cache}/ccache}"
            export SPOOL_DOWNLOAD_DIR="''${SPOOL_DOWNLOAD_DIR:-''${XDG_CACHE_HOME:-$HOME/.cache}/spool/downloads}"
            ;;
        esac
        unset ccache_root
      '';

      commonShellHook = pkgs: gitHooksShellHook + ccacheShellHook + ''
        export SSL_CERT_FILE=${pkgs.cacert}/etc/ssl/certs/ca-bundle.crt
        export CURL_CA_BUNDLE="$SSL_CERT_FILE"
        export NIX_ENFORCE_PURITY=0
        export SPOOL_ZSTD_SOURCE_DIR="${zstdSource pkgs}"

        export WEBOS_SDK_ROOT="''${WEBOS_SDK_ROOT:-$PWD/build/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot}"

        ${pkgs.lib.optionalString pkgs.stdenv.hostPlatform.isLinux ''
          export WAYLAND_PROTOCOLS_DIR="${pkgs.wayland-protocols}/share/wayland-protocols"
        ''}

        ${pkgs.lib.optionalString pkgs.stdenv.hostPlatform.isDarwin ''
          export GNU_ICONV_DYLIB="${pkgs.libiconvReal}/lib/libiconv.2.dylib"
          export SPOOL_MOLTENVK_ICD="${pkgs.moltenvk}/share/vulkan/icd.d/MoltenVK_icd.json"
          export SPOOL_VULKAN_LOADER="${pkgs.vulkan-loader}/lib/libvulkan.1.dylib"
          export QT_VULKAN_LIB="''${QT_VULKAN_LIB-$SPOOL_VULKAN_LOADER}"
          if [ -z "''${VK_DRIVER_FILES+x}''${VK_ICD_FILENAMES+x}''${VK_ADD_DRIVER_FILES+x}" ]; then
            export VK_DRIVER_FILES="$SPOOL_MOLTENVK_ICD"
          fi
        ''}
      '';

      sourceShellHook = pkgs: commonShellHook pkgs + ''
        # Keep the Qt source build hermetic with respect to Qt. mkShell's setup
        # hooks may set broad CMake/QML paths; the build script strips these too,
        # but clearing them here makes interactive diagnostics less confusing.
        unset Qt6_DIR Qt6Core_DIR Qt6Gui_DIR Qt6Widgets_DIR Qt6Qml_DIR Qt6Quick_DIR
        unset Qt6CoreTools_DIR Qt6GuiTools_DIR Qt6WidgetsTools_DIR Qt6QmlTools_DIR
        unset Qt6ShaderTools_DIR Qt6WaylandClient_DIR Qt6WaylandScannerTools_DIR
        unset QT_PLUGIN_PATH QML_IMPORT_PATH QML2_IMPORT_PATH QT_SELECT
        export QT_BUILD_CLEAN_POISONED=1

      '';

      nativeShellHook = pkgs: commonShellHook pkgs + ''
        # This shell intentionally includes Spool's tailored nixpkgs Qt
        # (spoolQt6) for native Linux/macOS development. Do not use it for
        # tools/webos-native/build-qt6.sh.
        # Keep desktop Qt plugins out of the shell. Wayland and the QML
        # modules are separate outputs, so expose only this build's Qt.
        export QT_PLUGIN_PATH="${pkgs.lib.makeSearchPath pkgs.spoolQt6.qtbase.qtPluginPrefix (nativeQtPackages pkgs)}"
        export QML_IMPORT_PATH="${pkgs.lib.makeSearchPath pkgs.spoolQt6.qtbase.qtQmlPrefix (nativeQtPackages pkgs)}"
        export QML2_IMPORT_PATH="$QML_IMPORT_PATH"
        # Nixpkgs Qt also consults this after the test launcher unsets QML_IMPORT_PATH.
        export NIXPKGS_QT6_QML_IMPORT_PATH="$QML_IMPORT_PATH"
        export SPOOL_QT_CMAKE_DIR="${pkgs.spoolQt6.qtbase}/lib/cmake/Qt6"
        native_qt_cmake_path="${pkgs.spoolQt6.qtbase}:${pkgs.spoolQt6.qtdeclarative}:${pkgs.spoolQt6.qtsvg}:${pkgs.spoolQt6.qttools}:${pkgs.spoolQt6.qtwebsockets}:${pkgs.spoolQt6.qtshadertools}"
        export CMAKE_PREFIX_PATH="$native_qt_cmake_path''${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}"
        unset native_qt_cmake_path
        export SPOOL_SHELL=1

        # macdeployqt and linuxdeploy-plugin-qt both discover plugins under one
        # Qt prefix, and every Qt module is a separate store path here. That
        # leaves qtimageformats invisible to packaging, so the bundles shipped
        # only qtbase's gif/ico/jpeg readers while ArtworkService asks Jellyfin
        # for webp. tools/lib/qt-deploy.sh and tools/package-appimage.sh take
        # qwebp from this prefix; both then assert it landed.
        export SPOOL_QT_EXTRA_PLUGIN_DIRS="${pkgs.spoolQt6.qtimageformats}/lib/qt-6/plugins"

        ${pkgs.lib.optionalString pkgs.stdenv.hostPlatform.isLinux ''
          # The test driver opts into these CPU drivers only inside its isolated
          # compositor. Do not replace the developer's normal desktop drivers.
          export SPOOL_TEST_DRI_DIR="${pkgs.spoolTestMesa}/lib/dri"
          export SPOOL_TEST_VULKAN_ICD="$(echo ${pkgs.spoolTestMesa}/share/vulkan/icd.d/lvp_icd.*.json)"
          export SPOOL_TEST_DRIVER_LIB_DIR="${pkgs.lib.makeLibraryPath [ pkgs.spoolTestMesa pkgs.libGL pkgs.vulkan-loader ]}"
          export SPOOL_TEST_EGL_VENDOR="${pkgs.spoolTestMesa}/share/glvnd/egl_vendor.d/50_mesa.json"

          # Make build/linux-release/mpv-prefix a copy of the shared libmpv for
          # this mpv commit, building it once per key, so that linux-dev
          # configures in a fresh worktree. Quiet unless it has to build.
          native_root="$(git rev-parse --show-toplevel 2>/dev/null || true)"
          if [ -n "$native_root" ] && [ -f "$native_root/tools/native-mpv.sh" ]; then
            bash "$native_root/tools/native-mpv.sh" \
              || echo "warning: could not build the shared libmpv; see $native_root/build/linux-release/mpv-store.log" >&2
            if [ -f "$native_root/build/linux-release/mpv-prefix/lib/pkgconfig/mpv.pc" ]; then
              export PKG_CONFIG_PATH="$native_root/build/linux-release/mpv-prefix/lib/pkgconfig''${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
            fi
          fi
          unset native_root
        ''}
      '';
      cachedNativeQtPackage = pkgs:
        let
          packages = nativeQtPackages pkgs ++ [
            pkgs.spoolQt6.qttools
            pkgs.spoolQcoro
          ];
        in
        pkgs.symlinkJoin {
          name = "spool-native-qt-${pkgs.spoolQt6.qtbase.version}";
          paths = pkgs.lib.unique (packages ++ map pkgs.lib.getDev packages);
        };

      androidQtHostPackage = pkgs:
        let
          qt = pkgs.spoolQt6.overrideScope (_qtFinal: qtPrev: {
            qtdeclarative = qtPrev.qtdeclarative.overrideAttrs (old: {
              # The mobile phase targets share the real app's recursive
              # scanner exclusions. Upstream -exclude alone skips only the
              # named directory's direct files, not its vendored descendants.
              patches = (old.patches or []) ++ [
                ./tools/webos-native/patches/qtdeclarative-6.12-qmlimportscanner-exclude-subtrees.patch
              ];
              # Match the webOS host-tools profile: without an imported qsb,
              # qtdeclarative skips Quick, Controls and styles, not QML tools.
              cmakeFlags = builtins.filter (flag:
                !pkgs.lib.hasPrefix "-DQt6ShaderToolsTools_DIR=" flag) old.cmakeFlags ++ [
                "-DCMAKE_DISABLE_FIND_PACKAGE_Qt6ShaderToolsTools=TRUE"
                "-DFEATURE_quick_vectorimage=OFF"
              ];
            });
            qttools = qtPrev.qttools.overrideAttrs (old: {
              cmakeFlags = old.cmakeFlags ++ [
                "-DFEATURE_linguist=ON"
                "-DFEATURE_assistant=OFF"
                "-DFEATURE_designer=OFF"
                "-DFEATURE_distancefieldgenerator=OFF"
                "-DFEATURE_pixeltool=OFF"
                "-DFEATURE_qdoc=OFF"
                "-DFEATURE_qtattributionsscanner=OFF"
                "-DFEATURE_qtdiag=OFF"
                "-DFEATURE_qtplugininfo=OFF"
              ];
            });
          });
          # moc/rcc/androiddeployqt, QML generators, qsb and translation tools.
          # QtGui remains a dependency of the shader and QML tools; native
          # QCoro, WebSockets, image-format plugins and Wayland do not.
          packages = with qt; [ qtbase qtdeclarative qtshadertools qttools ];
        in pkgs.symlinkJoin {
          name = "spool-android-qt-host-${toolchain.qt.version}";
          paths = pkgs.lib.unique (packages ++ map pkgs.lib.getDev packages);
        };

      cachedNativePackage = pkgs:
        pkgs.stdenv.mkDerivation {
          pname = "spool";
          version = pkgs.lib.removeSuffix "\n" (builtins.readFile ./VERSION);
          src = builtins.path {
            path = self;
            name = "spool-source";
            filter = path: _: baseNameOf path != "mpv";
          };

          nativeBuildInputs = nativePackages pkgs ++ [ pkgs.spoolQt6.wrapQtAppsHook ];
          SPOOL_ZSTD_SOURCE_DIR = zstdSource pkgs;
          dontWrapQtApps = pkgs.stdenv.hostPlatform.isDarwin;
          dontConfigure = true;
          dontInstall = true;
          qtWrapperArgs = pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux [
            "--prefix"
            "PATH"
            ":"
            (pkgs.lib.makeBinPath [ pkgs.libsecret ])
          ];

          postUnpack = ''
            rm -rf "$sourceRoot/mpv"
            cp -R ${mpv-src} "$sourceRoot/mpv"
            chmod -R u+w "$sourceRoot/mpv"
          '';

          buildPhase = ''
            patchShebangs mpv/TOOLS
            runHook preBuild
            export HOME="$TMPDIR/home"
            export XDG_CACHE_HOME="$TMPDIR/cache"
            export SPOOL_SHELL=1
            export SPOOL_QT_CMAKE_DIR="${pkgs.spoolQt6.qtbase}/lib/cmake/Qt6"
            export CMAKE_PREFIX_PATH="${pkgs.spoolQt6.qtbase}:${pkgs.spoolQt6.qtdeclarative}:${pkgs.spoolQt6.qtsvg}:${pkgs.spoolQt6.qttools}:${pkgs.spoolQt6.qtwebsockets}:${pkgs.spoolQt6.qtshadertools}''${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}"
            mkdir -p "$HOME" "$XDG_CACHE_HOME"

            ${if pkgs.stdenv.hostPlatform.isDarwin then ''
              export PATH="$PATH:/usr/bin:/bin"
              BUILD_ROOT="$TMPDIR/spool-build" \
              MPV_PREFIX="$out" \
              APP_INSTALL="$out/Applications" \
              DEPLOY_APP=0 \
              SPOOL_MACOS_CREDENTIAL_SERVICE=com.sachk.spool \
                bash tools/build-macos.sh
            '' else ''
              BUILD_ROOT="$TMPDIR/spool-build" \
              APP_INSTALL="$out" \
                bash tools/build-linux-release.sh
            ''}
            runHook postBuild
          '';

          meta = {
            description = "Spool";
            license = pkgs.lib.licenses.gpl3Plus;
            platforms = systems;
          };
        };

    in
    {
      packages = forAllSystems (pkgs: let
        cachedPkgs = cachePkgsFor pkgs.stdenv.hostPlatform.system;
      in {
        default = cachedNativePackage cachedPkgs;
        native-cache = cachedNativePackage cachedPkgs;
        native-qt-cache = cachedNativeQtPackage cachedPkgs;
      } // pkgs.lib.optionalAttrs pkgs.stdenv.hostPlatform.isLinux {
        appimage-test-tools = pkgs.symlinkJoin {
          name = "appimage-test-tools";
          paths = [ pkgs.bubblewrap pkgs.alsa-plugins ];
        };
        appimage-fcitx = pkgs.kdePackages.fcitx5-qt.override {
          inherit (pkgs.spoolQt6) qtbase qtwayland wrapQtAppsHook;
        };
        android-emulator = (androidEnvironment pkgs).emulator;
        android-tv-emulator = (androidEnvironment pkgs).tvEmulator;
        # Both native and android-journey need the full fixture encoder.
        journey-ffmpeg = pkgs.lib.getBin (spoolFfmpegFor pkgs);
      });

      devShells = forAllSystems (pkgs:
        let
          system = pkgs.stdenv.hostPlatform.system;
          lintPkgs = import (nixpkgsFor system) {
            inherit system;
            overlays = [ pinnedQtOverlay ];
          };
          android = androidEnvironment pkgs;
          androidQtHost = androidQtHostPackage pkgs;
        in {
        default = pkgs.mkShell {
          packages = sourceBuildPackages pkgs;
          shellHook = sourceShellHook pkgs;
        };

        lint = lintPkgs.mkShell {
          packages = with lintPkgs; [
            python3
            qt6.qtdeclarative
            (qmlToolWrappers lintPkgs lintPkgs.qt6)
          ];
          shellHook = gitHooksShellHook;
        };

        qt-source = pkgs.mkShell {
          packages = sourceBuildPackages pkgs;
          shellHook = sourceShellHook pkgs;
        };

        native = pkgs.mkShell {
          packages = nativePackages pkgs ++ pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux
            (with pkgs; [ nginxStable iproute2 util-linux ethtool iputils python3Packages.h2 python3Packages.aioquic ]);
          shellHook = nativeShellHook pkgs;
        };

        android = pkgs.mkShell {
          packages = with pkgs; [
            android.sdk
            androidQtHost
            autoconf
            automake
            bashInteractive
            ccache
            cmake
            curl
            git
            imagemagick
            jdk17_headless
            jq
            libtool
            meson
            nasm
            ninja
            perl
            pkg-config
            python3
            yasm
          ] ++ lib.optionals stdenv.hostPlatform.isLinux [ util-linux ];
          ANDROID_HOME = "${android.sdk}/libexec/android-sdk";
          ANDROID_SDK_ROOT = "${android.sdk}/libexec/android-sdk";
          ANDROID_NDK_ROOT = "${android.sdk}/libexec/android-sdk/ndk/${androidToolchain.ndkVersion}";
          JAVA_HOME = pkgs.jdk17_headless.home;
          SPOOL_ANDROID_QT_HOST = "${androidQtHost}";
          shellHook = gitHooksShellHook + ccacheShellHook;
        };

        android-packaging = pkgs.mkShell {
          packages = with pkgs; [
            android.sdk
            bashInteractive
            git
            jdk17_headless
            python3
          ];
          ANDROID_HOME = "${android.sdk}/libexec/android-sdk";
          ANDROID_SDK_ROOT = "${android.sdk}/libexec/android-sdk";
          JAVA_HOME = pkgs.jdk17_headless.home;
          shellHook = gitHooksShellHook;
        };
      } // pkgs.lib.optionalAttrs pkgs.stdenv.hostPlatform.isLinux {
        android-journey = pkgs.mkShell {
          packages = with pkgs; [
            cmake ninja python3 spoolQt6.qtbase spoolQt6.qtwebsockets
            (lib.getBin (spoolFfmpegFor pkgs)) tesseract
          ];
        };

        windows-proton = pkgs.mkShell {
          packages = with pkgs; [
            umu-launcher vulkan-tools python3 msitools gcab p7zip
            curl git jq
            podman util-linux
          ];
        };
      });

      apps = forAllSystems (pkgs:
        let
          system = pkgs.stdenv.hostPlatform.system;
          cachedPkgs = cachePkgsFor system;
          cachedPackage = cachedNativePackage cachedPkgs;
          android = androidEnvironment pkgs;
          cachedQtPluginPath =
            cachedPkgs.lib.makeSearchPath cachedPkgs.spoolQt6.qtbase.qtPluginPrefix
              (nativeQtPackages cachedPkgs);
          cachedQmlImportPath =
            cachedPkgs.lib.makeSearchPath cachedPkgs.spoolQt6.qtbase.qtQmlPrefix
              (nativeQtPackages cachedPkgs);
          cachedRuntimeLibPath =
            cachedPkgs.lib.makeLibraryPath (nativeRuntimePackages cachedPkgs);
          cachedPackageDerivation =
            builtins.unsafeDiscardStringContext cachedPackage.drvPath;
          immutableRevision = self ? rev && !(self ? dirtyRev);
          stagedSourceId = builtins.substring 0 12
            (builtins.hashString "sha256" "${self}-${mpv-src}");
          buildScript =
            if pkgs.stdenv.hostPlatform.isDarwin
            then "tools/build-macos.sh"
            else "tools/build-linux-release.sh";
          buildCommand =
            if pkgs.stdenv.hostPlatform.isDarwin
            then ''APP_INSTALL="$REPO_ROOT/build/macos/run-install" DEPLOY_APP=0 exec bash ${buildScript}''
            else "exec bash ${buildScript}";
          binaryPath =
            if pkgs.stdenv.hostPlatform.isDarwin
            then "build/macos/run-install/Spool.app/Contents/MacOS/Spool"
            else "build/linux-release/install/bin/spool";
          nativeBuildStamp =
            if pkgs.stdenv.hostPlatform.isDarwin
            then "build/macos/.spool-nix-source-id"
            else "build/linux-release/.spool-nix-source-id";
          mpvLibraryPath =
            if pkgs.stdenv.hostPlatform.isDarwin
            then "build/macos/mpv-prefix/lib"
            else "build/linux-release/mpv-prefix/lib";
          libraryPathVariable =
            if pkgs.stdenv.hostPlatform.isDarwin
            then "DYLD_LIBRARY_PATH"
            else "LD_LIBRARY_PATH";
          qtPluginPath =
            pkgs.lib.makeSearchPath pkgs.spoolQt6.qtbase.qtPluginPrefix
              (nativeQtPackages pkgs);
          qmlImportPath =
            pkgs.lib.makeSearchPath pkgs.spoolQt6.qtbase.qtQmlPrefix
              (nativeQtPackages pkgs);
          nativeRuntimeLibPath = pkgs.lib.makeLibraryPath (nativeRuntimePackages pkgs);
          appBuildDir =
            if pkgs.stdenv.hostPlatform.isDarwin
            then "build/macos/app"
            else "build/linux-release/app";
          # One driver runs the complete traditional phase before real GUI e2e,
          # retaining both failures rather than excluding GPU consumers on Linux.
          nativeEnvironmentScrub = ''PATH=$(printf %s "$PATH" | tr ":" "\n" | grep -v webos-sdk | paste -sd:); export PATH; unset WEBOS_SDK_ROOT QT_PLUGIN_PATH QML2_IMPORT_PATH QML_IMPORT_PATH'';
          testScript = pkgs.writeShellScript "spool-tests" ''
            set -euo pipefail
            ${nativeEnvironmentScrub}
            cd "$1"
            shift
            ${pkgs.lib.optionalString pkgs.stdenv.hostPlatform.isDarwin ''
              workers="$(sysctl -n hw.ncpu)"
              if (( workers > 32 )); then workers=32; fi
              set -- --workers "$workers" "$@"
            ''}
            exec python3 tools/run-tests.py --build-dir ${appBuildDir} "$@"
          '';
          # Development apps resolve the checkout, optionally build the
          # selected native variant, then launch it inside the #native shell.
          makeRunner = {
            name,
            launchPrefix ? "",
            cmakeExtraArgs ? "",
            buildRoot ? "",
            buildBeforeRun ? false,
            buildOnly ? false,
            runTests ? false,
            localProviders ? false,
            controlCli ? false,
            checkoutScript ? "",
          }:
            let
              runnerBinaryPath =
                if controlCli then "${buildRoot}/" + (if pkgs.stdenv.hostPlatform.isDarwin then "run-install" else "install") + "/bin/spoolet"
                else
                if buildRoot == "" then binaryPath
                else if pkgs.stdenv.hostPlatform.isDarwin
                then "${buildRoot}/run-install/Spool.app/Contents/MacOS/Spool"
                else "${buildRoot}/install/bin/spool";
              runnerMpvLibraryPath =
                if buildRoot == "" then mpvLibraryPath
                else "${buildRoot}/mpv-prefix/lib";
              runnerBuildStamp =
                if buildRoot != "" then "${buildRoot}/.spool-nix-source-id"
                else if pkgs.stdenv.hostPlatform.isDarwin then "build/macos/.spool-nix-source-id"
                else "build/linux-release/.spool-nix-source-id";
              buildRootExport = pkgs.lib.optionalString (buildRoot != "")
                ''export BUILD_ROOT="$REPO_ROOT/${buildRoot}"; '';
              runnerBuildCommand =
                if pkgs.stdenv.hostPlatform.isDarwin && buildRoot != ""
                then ''APP_INSTALL="$REPO_ROOT/${buildRoot}/run-install" DEPLOY_APP=0 exec bash ${buildScript}''
                else buildCommand;
            in pkgs.writeShellScriptBin name ''
            export PATH="${pkgs.lib.makeBinPath ([ pkgs.nix pkgs.bashInteractive pkgs.coreutils pkgs.gnugrep pkgs.gnused ] ++ pkgs.lib.optional (localProviders || checkoutScript != "") pkgs.python3)}:$PATH"
            set -euo pipefail

            FLAKE_SOURCE="${self}"
            MPV_SOURCE="${mpv-src}"

            is_repo_root() {
              [ -f "$1/CMakeLists.txt" ] && [ -f "$1/tools/build-macos.sh" ] && [ -f "$1/mpv/meson.build" ]
            }

            stage_flake_source() {
              cache_base="''${XDG_CACHE_HOME:-$HOME/.cache}/spool/nix-run"
              staged="$cache_base/${stagedSourceId}"
              marker="$staged/.spool-staged-source"
              if [ ! -f "$marker" ]; then
                tmp="$cache_base/.${stagedSourceId}.$$"
                rm -rf "$tmp"
                mkdir -p "$cache_base"
                cp -R "$FLAKE_SOURCE/." "$tmp"
                chmod -R u+w "$tmp"
                rm -rf "$tmp/mpv"
                ln -s "$MPV_SOURCE" "$tmp/mpv"
                printf '%s\n' "${stagedSourceId}" > "$tmp/.spool-staged-source"
                rm -rf "$staged"
                mv "$tmp" "$staged"
              fi
              printf '%s\n' "$staged"
            }

            if [ -n "''${SPOOL_REPO:-}" ]; then
              REPO_ROOT="$SPOOL_REPO"
              if ! is_repo_root "$REPO_ROOT"; then
                echo "error: SPOOL_REPO does not point to a usable spool checkout: $REPO_ROOT" >&2
                exit 1
              fi
            elif is_repo_root "$PWD"; then
              REPO_ROOT="$PWD"
            else
              ${pkgs.lib.optionalString (localProviders || checkoutScript != "") ''
              echo "error: run this local-provider workflow from the checkout root or set SPOOL_REPO" >&2
              exit 1
              ''}
              REPO_ROOT="$(stage_flake_source)"
            fi
            cd "$REPO_ROOT"
            export REPO_ROOT

            ${pkgs.lib.optionalString (checkoutScript != "") ''
            exec bash "$REPO_ROOT/${checkoutScript}" "$@"
            ''}
            ${pkgs.lib.optionalString localProviders ''
            if [ "''${1:-}" = "--dry-run" ]; then
              exec bash "$REPO_ROOT/tools/build-local-providers.sh" "$@"
            fi
            ''}

            BIN="$REPO_ROOT/${runnerBinaryPath}"
            BUILD_STAMP="$REPO_ROOT/${runnerBuildStamp}"

            # Strip webOS cross state so native Linux builds do not pick up the
            # old SDK wayland-scanner/cross toolchain.
            scrub='${nativeEnvironmentScrub}'

            if ${if buildBeforeRun then "true" else "false"}; then
              if ${if localProviders then "false" else "true"} && [ -x "$BIN" ] && [ -f "$BUILD_STAMP" ] && [ "$(cat "$BUILD_STAMP")" = "${stagedSourceId}" ]; then
                echo "native build is current (${stagedSourceId}); skipping rebuild"
              else
                ${if localProviders then ''
                # Sibling changes are not part of the flake source ID.
                nix develop "$REPO_ROOT#native" -c bash --noprofile --norc -c "$scrub"'; exec bash "$REPO_ROOT/tools/build-local-providers.sh"'
                '' else ''
                nix develop "$REPO_ROOT#native" -c bash --noprofile --norc -c "$scrub; ${buildRootExport}export SPOOL_CMAKE_EXTRA_ARGS='${cmakeExtraArgs}'; ${runnerBuildCommand}"
                ''}
                mkdir -p "$(dirname "$BUILD_STAMP")"
                printf '%s\n' "${stagedSourceId}" > "$BUILD_STAMP"
              fi
            elif [ ! -x "$BIN" ]; then
              echo "error: native app is not built: $BIN" >&2
              echo "build it first with: nix run .#${if localProviders then "local-providers-build" else if buildRoot == "" then "build" else "image-debug-build"}" >&2
              exit 1
            fi

            if ${if runTests then "true" else "false"}; then
              exec nix develop "$REPO_ROOT#native" -c ${testScript} "$REPO_ROOT" "$@"
            fi

            if ${if buildOnly then "true" else "false"}; then
              exit 0
            fi

            export MPV_LIB="$REPO_ROOT/${runnerMpvLibraryPath}"
            runtime_env='eval "current_lib_path=\"''${${libraryPathVariable}:-}\""; export ${libraryPathVariable}="$MPV_LIB:${nativeRuntimeLibPath}''${current_lib_path:+:$current_lib_path}"; export QT_PLUGIN_PATH="${qtPluginPath}"; export QML2_IMPORT_PATH="${qmlImportPath}"; export QML_IMPORT_PATH="$QML2_IMPORT_PATH"'
            export LC_NUMERIC=C
            exec nix develop "$REPO_ROOT#native" -c bash --noprofile --norc -c "$scrub; $runtime_env"'; exec ${launchPrefix}"$@"' _ "$BIN" "$@"
          '';

          builder = makeRunner {
            name = "spool-build";
            buildBeforeRun = true;
            buildOnly = true;
          };

          runner = makeRunner {
            name = "spool-run";
            buildBeforeRun = true;
          };

          localProviderBuildRoot = if pkgs.stdenv.hostPlatform.isDarwin
            then "build/macos-local-providers"
            else "build/linux-release-local-providers";
          localProviderRunner = makeRunner {
            name = "spool-local-providers";
            buildRoot = localProviderBuildRoot;
            buildBeforeRun = true;
            localProviders = true;
          };
          localProviderBuilder = makeRunner {
            name = "spool-local-providers-build";
            buildRoot = localProviderBuildRoot;
            buildBeforeRun = true;
            buildOnly = true;
            localProviders = true;
          };
          spooletRunner = makeRunner {
            name = "spoolet";
            buildRoot = localProviderBuildRoot;
            localProviders = true;
            controlCli = true;
          };
          localProviderIpkBuilder = makeRunner {
            name = "spool-local-providers-ipk";
            checkoutScript = "local-docs/build-local-providers-ipk.sh";
          };

          # A commit does not change the source tree the checkout build was
          # made from. Reuse that exact build before asking Cachix for the
          # immutable package; if there is no matching checkout build, clean
          # revisions retain the package substitution path and dirty trees
          # retain the incremental build path.
          defaultRunner =
            assert builtins.getContext cachedPackageDerivation == {};
            pkgs.writeShellScriptBin "spool-default" ''
            export PATH="${pkgs.lib.makeBinPath [ pkgs.nix pkgs.bashInteractive pkgs.coreutils ]}:$PATH"
            set -euo pipefail

            is_repo_root() {
              [ -f "$1/CMakeLists.txt" ] && [ -f "$1/tools/build-macos.sh" ] && [ -f "$1/mpv/meson.build" ]
            }

            if [ -n "''${SPOOL_REPO:-}" ]; then
              CHECKOUT="$SPOOL_REPO"
              if ! is_repo_root "$CHECKOUT"; then
                echo "error: SPOOL_REPO does not point to a usable spool checkout: $CHECKOUT" >&2
                exit 1
              fi
            elif is_repo_root "$PWD"; then
              CHECKOUT="$PWD"
            else
              CHECKOUT=""
            fi

            if [ -n "$CHECKOUT" ]; then
              BIN="$CHECKOUT/${binaryPath}"
              BUILD_STAMP="$CHECKOUT/${nativeBuildStamp}"
              if [ -x "$BIN" ] && [ -f "$BUILD_STAMP" ] && [ "$(cat "$BUILD_STAMP")" = "${stagedSourceId}" ]; then
                echo "native checkout build is current (${stagedSourceId}); reusing it"
                cd "$CHECKOUT"
                exec "${runner}/bin/spool-run" "$@"
              fi
            fi

            if ! ${if immutableRevision then "true" else "false"}; then
              exec "${runner}/bin/spool-run" "$@"
            fi

            echo "no current checkout build; checking immutable package caches"
            CACHED_OUT="$(nix-store --realise "${cachedPackageDerivation}")"
            export LC_NUMERIC=C
            ${if pkgs.stdenv.hostPlatform.isDarwin then ''
              export DYLD_LIBRARY_PATH="$CACHED_OUT/lib:${cachedRuntimeLibPath}''${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
              export QT_PLUGIN_PATH="${cachedQtPluginPath}"
              export QML2_IMPORT_PATH="${cachedQmlImportPath}"
              export QT_VULKAN_LIB="''${QT_VULKAN_LIB-${cachedPkgs.vulkan-loader}/lib/libvulkan.1.dylib}"
              if [ -z "''${VK_DRIVER_FILES+x}''${VK_ICD_FILENAMES+x}''${VK_ADD_DRIVER_FILES+x}" ]; then
                export VK_DRIVER_FILES="${cachedPkgs.moltenvk}/share/vulkan/icd.d/MoltenVK_icd.json"
              fi
              export QML_IMPORT_PATH="$QML2_IMPORT_PATH"
              exec "$CACHED_OUT/Applications/Spool.app/Contents/MacOS/Spool" "$@"
            '' else ''
              exec "$CACHED_OUT/bin/spool" "$@"
            ''}
          '';

          # Same build and unified test driver the release workflow runs.
          tester = makeRunner {
            name = "spool-tests";
            buildBeforeRun = true;
            runTests = true;
          };
          noBuildRunner = makeRunner { name = "spool-run-no-build"; };
          imageDebugRunner = makeRunner {
            name = "spool-image-debug";
            cmakeExtraArgs = "-DSPOOL_ARTWORK_ASPECT_DIAGNOSTICS=ON";
            buildRoot = if pkgs.stdenv.hostPlatform.isDarwin
              then "build/macos-image-debug"
              else "build/linux-release-image-debug";
          };
          imageDebugBuilder = makeRunner {
            name = "spool-image-debug-build";
            cmakeExtraArgs = "-DSPOOL_ARTWORK_ASPECT_DIAGNOSTICS=ON";
            buildRoot = if pkgs.stdenv.hostPlatform.isDarwin
              then "build/macos-image-debug"
              else "build/linux-release-image-debug";
            buildBeforeRun = true;
            buildOnly = true;
          };


          # GammaRay launches the target and opens its introspection GUI. The
          # nixpkgs `gammaray` probe must match the app's Qt; the #native shell
          # builds the app against nixpkgs Qt, so they line up.
          gammarayRunner = makeRunner {
            name = "spool-gammaray";
            # QuickInspector updates its scene-graph model on every render and
            # crashes GammaRay 3.4 during the mpv overlay transition. Keep the
            # default profiling runner stable; use .#gammaray-full for Quick Scenes.
            launchPrefix = "env GAMMARAY_DisabledPlugins=gammaray_quickinspector ${pkgs.gammaray}/bin/gammaray ";
          };

          gammarayFullRunner = makeRunner {
            name = "spool-gammaray-full";
            launchPrefix = "${pkgs.gammaray}/bin/gammaray ";
          };
        in {
          build = {
            type = "app";
            program = "${builder}/bin/spool-build";
          };

          local-providers = {
            type = "app";
            program = "${localProviderRunner}/bin/spool-local-providers";
          };
          local-providers-build = {
            type = "app";
            program = "${localProviderBuilder}/bin/spool-local-providers-build";
          };
          local-providers-ipk = {
            type = "app";
            program = "${localProviderIpkBuilder}/bin/spool-local-providers-ipk";
          };
          spoolet = {
            type = "app";
            program = "${spooletRunner}/bin/spoolet";
          };

          # Prefer an exact checkout build even after its source is committed.
          # Without one, dirty trees build incrementally and clean revisions
          # realise the immutable package that release CI publishes to Cachix.
          default = {
            type = "app";
            program = "${defaultRunner}/bin/spool-default";
          };

          run = {
            type = "app";
            program = "${noBuildRunner}/bin/spool-run-no-build";
          };

          tests = {
            type = "app";
            program = "${tester}/bin/spool-tests";
          };

          image-debug = {
            type = "app";
            program = "${imageDebugRunner}/bin/spool-image-debug";
          };

          image-debug-build = {
            type = "app";
            program = "${imageDebugBuilder}/bin/spool-image-debug-build";
          };
        } // pkgs.lib.optionalAttrs pkgs.stdenv.hostPlatform.isLinux {
          windows-proton-build = {
            type = "app";
            program = "${pkgs.writeShellApplication {
              name = "spool-windows-proton-build";
              runtimeInputs = with pkgs; [
                umu-launcher python3 msitools gcab p7zip curl git jq
                podman util-linux
              ];
              text = builtins.readFile ./tools/windows/proton-build.sh;
            }}/bin/spool-windows-proton-build";
          };
          windows-proton-run = {
            type = "app";
            program = "${pkgs.writeShellApplication {
              name = "spool-windows-proton-run";
              runtimeInputs = [ pkgs.umu-launcher pkgs.git ];
              text = builtins.readFile ./tools/windows/proton-run.sh;
            }}/bin/spool-windows-proton-run";
          };
          android-emulator = {
            type = "app";
            program = "${android.emulator}/bin/run-test-emulator";
          };
          android-tv-emulator = {
            type = "app";
            program = "${android.tvEmulator}/bin/run-test-emulator";
          };

          gammaray = {
            type = "app";
            program = "${gammarayRunner}/bin/spool-gammaray";
          };

          gammaray-full = {
            type = "app";
            program = "${gammarayFullRunner}/bin/spool-gammaray-full";
          };
        });
    };
}
