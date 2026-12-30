#!/usr/bin/env bash
# In the native shell, after package-appimage.sh. No host display, sound or Nix store.
set -euo pipefail
appdir=$(realpath "${1:-build/appimage/AppDir}")
tools=$(nix build --no-link --print-out-paths .#appimage-test-tools)
work=$(mktemp -d)
cd "$work"
mkdir bin lib64 plugins host
# Give AppRun ordinary host tools, including a loader at the FHS path.
for tool in bash env dirname readlink sort head; do
  cp -L "$(command -v "$tool")" "bin/$tool"
  ldd "bin/$tool" | awk '/=> \// {print $3}' | xargs -r cp -L --update=none -t lib64
  chmod u+w "bin/$tool"
  patchelf --set-interpreter /lib64/ld-linux-x86-64.so.2 --set-rpath /lib64 "bin/$tool"
done
cp "$(pkg-config --variable=libdir libpipewire-0.3)/alsa-lib/libasound_module_pcm_pipewire.so" plugins/
cp "$tools/lib/alsa-lib/libasound_module_pcm_pulse.so" plugins/
# A Nix shell puts a getconf for another glibc first.
printf '#!/bin/bash\necho glibc 99\n' >host/getconf
cat >host/xdg-open <<'HOST'
#!/bin/bash
[[ $PATH == /host:/bin && $LD_LIBRARY_PATH == /viewer && $QT_PLUGIN_PATH == 'original path' &&
   $QT_QPA_PLATFORMTHEME == gtk3 && $QT_QPA_PLATFORM_PLUGIN_PATH == 'original path' && $QML2_IMPORT_PATH == 'original path' &&
   $QML_IMPORT_PATH == 'original path' && $SPA_PLUGIN_DIR == 'original path' &&
   $PIPEWIRE_MODULE_DIR == 'original path' && $PIPEWIRE_CONFIG_DIR == 'original path' &&
   ! -v SPOOL_ELF_LOADER && ! -v XLOCALEDIR && ! -v QT_QPA_PLATFORM ]]
HOST
chmod +x host/*
ln -s xdg-open host/gdb
ln -s xdg-open host/ssh
# A host manifest names a lib64 driver. Record discovery without using a GPU.
cat >icd.c <<'C'
#include <stdlib.h>
__attribute__((constructor)) static void loaded(void)
{
    setenv("ICD_LOADED", "yes", 1);
}
C
cc -shared -fPIC icd.c -o icd.so
echo '{"file_format_version":"1.0.0","ICD":{"library_path":"/usr/lib64/icd.so","api_version":"1.0.0"}}' >test.json
cat >probe.c <<'C'
#include <alsa/asoundlib.h>
#include <dlfcn.h>
#include <pipewire/pipewire.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
static void check(const char *name, int ok)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    failed |= !ok;
}
static int equal(const char *key, const char *value)
{
    return getenv(key) && !strcmp(getenv(key), value);
}
static void plugin(const char *path)
{
    void *handle = dlopen(path, RTLD_NOW);
    if (!handle)
        fprintf(stderr, "%s\n", dlerror());
    check(path, handle != NULL);
}
static void alsa_plugin(const char *name)
{
    char path[4096];
    if (snd_dlpath(path, sizeof(path), name) < 0)
        check(name, 0);
    else
        plugin(path);
}
int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "missing")) {
        execl("/bin/bash", "bash", "-c",
            "for cmd in xdg-open gdb ssh; do "
            "if type -P \"$cmd\"; then echo FAIL unexpected \"$cmd\"; exit 1; fi; done; echo PASS absent commands", NULL);
        return 1;
    }
    if (argc == 2 && !strcmp(argv[1], "xcb"))
        return !equal("QT_QPA_PLATFORM", "xcb");
    if (argc > 1) {
        for (int i = 1; i < argc; i++)
            check(argv[i], equal(argv[i], "viewer"));
        return failed;
    }
    check("bundled glibc", getenv("SPOOL_ELF_LOADER") != NULL);
    check("QT_QPA_PLATFORMTHEME", equal("QT_QPA_PLATFORMTHEME", "xdgdesktopportal"));
    check("QT_PLUGIN_PATH", equal("QT_PLUGIN_PATH", "/app/usr/plugins"));
    check("QT_QPA_PLATFORM_PLUGIN_PATH", equal("QT_QPA_PLATFORM_PLUGIN_PATH", "/app/usr/plugins/platforms"));
    check("QML_IMPORT_PATH", equal("QML_IMPORT_PATH", "/app/usr/qml"));
    check("QML2_IMPORT_PATH", equal("QML2_IMPORT_PATH", "/app/usr/qml"));
    check("SPA_PLUGIN_DIR", equal("SPA_PLUGIN_DIR", "/app/usr/lib/spa-0.2"));
    check("PIPEWIRE_MODULE_DIR", equal("PIPEWIRE_MODULE_DIR", "/app/usr/lib/pipewire-0.3"));
    check("PIPEWIRE_CONFIG_DIR", equal("PIPEWIRE_CONFIG_DIR", "/app/usr/share/pipewire"));
    void *vk = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!vk)
        return 2;
    int (*enumerate)(const char *, unsigned *, void *) = dlsym(vk, "vkEnumerateInstanceExtensionProperties");
    unsigned count = 0;
    if (enumerate)
        enumerate(NULL, &count, NULL);
    check("Vulkan lib64 manifest", equal("ICD_LOADED", "yes"));
    check("platform", equal("QT_QPA_PLATFORM", "wayland;xcb"));
    check("VA-API", getenv("LIBVA_DRIVERS_PATH") && strstr(getenv("LIBVA_DRIVERS_PATH"), "/usr/lib64/dri"));
    check("VDPAU", equal("VDPAU_DRIVER_PATH", "/usr/lib64/vdpau"));
    snd_pcm_t *pcm;
    int result = snd_pcm_open(&pcm, "null", SND_PCM_STREAM_PLAYBACK, 0);
    check("ALSA null", result == 0);
    if (!result)
        snd_pcm_close(pcm);
    check("ALSA plugins", equal("ALSA_PLUGIN_DIR", "/usr/lib64/alsa-lib"));
    alsa_plugin("libasound_module_pcm_pipewire.so");
    alsa_plugin("libasound_module_pcm_pulse.so");
    pw_init(NULL, NULL);
    struct pw_main_loop *loop = pw_main_loop_new(NULL);
    struct pw_context *context = loop ? pw_context_new(pw_main_loop_get_loop(loop), NULL, 0) : NULL;
    check("PipeWire client", context != NULL);
    if (context)
        pw_context_destroy(context);
    if (loop)
        pw_main_loop_destroy(loop);
    struct xkb_context *xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_compose_table *table = xkb_compose_table_new_from_locale(xkb, "en_US.UTF-8", 0);
    struct xkb_compose_state *state = table ? xkb_compose_state_new(table, 0) : NULL;
    if (state) {
        xkb_compose_state_feed(state, XKB_KEY_dead_acute);
        xkb_compose_state_feed(state, XKB_KEY_a);
    }
    check("dead acute", state && xkb_compose_state_get_one_sym(state) == XKB_KEY_aacute);
    if (state) {
        xkb_compose_state_reset(state);
        xkb_compose_state_feed(state, XKB_KEY_Multi_key);
        xkb_compose_state_feed(state, XKB_KEY_asciitilde);
        xkb_compose_state_feed(state, XKB_KEY_n);
    }
    check("Compose", state && xkb_compose_state_get_one_sym(state) == XKB_KEY_ntilde);
    plugin("/app/usr/plugins/platforminputcontexts/libfcitx5platforminputcontextplugin.so");
    const char *commands[] = {"xdg-open", "gdb", "ssh"};
    for (size_t i = 0; i < 3; ++i) {
        pid_t pid = fork();
        if (!pid) {
            execlp(commands[i], commands[i], "dummy", NULL);
            _exit(127);
        }
        int status;
        check(commands[i], pid > 0 && waitpid(pid, &status, 0) == pid && status == 0);
    }
    return failed;
}
C
read -ra flags <<<"$(pkg-config --cflags --libs alsa libpipewire-0.3 xkbcommon)"
cc probe.c -o probe "${flags[@]}"
patchelf --remove-rpath --set-interpreter /lib64/ld-linux-x86-64.so.2 probe
sandbox=("$tools/bin/bwrap" --unshare-all --die-with-parent --clearenv --proc /proc --dev /dev
  --ro-bind "$PWD/icd.so" /usr/lib64/icd.so --ro-bind "$PWD/test.json" /usr/share/vulkan/icd.d/test.json
  --ro-bind "$appdir" /app --ro-bind "$PWD/probe" /app/usr/bin/spool
  --symlink /bin /usr/bin --ro-bind "$PWD/bin" /bin --ro-bind "$PWD/lib64" /lib64
  --ro-bind "$PWD/plugins" /usr/lib64/alsa-lib --dir /usr/lib64/vdpau
  --ro-bind "$(pkg-config --variable=prefix alsa)/share/alsa" /usr/share/alsa
  --ro-bind "$PWD/host" /host --setenv PATH /host:/bin --setenv HOME /tmp --setenv DISPLAY :99 --dir /tmp
  --setenv XDG_DATA_HOME /tmp/data --setenv SPOOL_CREDENTIAL_STORE_DIR /tmp/store
  --setenv QT_QPA_PLATFORMTHEME gtk3 --setenv LD_LIBRARY_PATH /viewer)
for key in QT_PLUGIN_PATH QT_QPA_PLATFORM_PLUGIN_PATH QML2_IMPORT_PATH QML_IMPORT_PATH \
           SPA_PLUGIN_DIR PIPEWIRE_MODULE_DIR PIPEWIRE_CONFIG_DIR; do
  sandbox+=(--setenv "$key" 'original path')
done
keys=(QT_QPA_PLATFORM LIBVA_DRIVERS_PATH VDPAU_DRIVER_PATH ALSA_CONFIG_DIR ALSA_CONFIG_PATH ALSA_PLUGIN_DIR
      XLOCALEDIR QT_IM_MODULE)
overrides=()
for key in "${keys[@]}"; do overrides+=(--setenv "$key" viewer); done
status=0
timeout 15 "${sandbox[@]}" /app/AppRun || status=1
timeout 15 "${sandbox[@]}" --symlink /nix/store/test-appimage-run-0-init /init "${overrides[@]}" /app/AppRun "${keys[@]}" || status=1
timeout 15 "${sandbox[@]}" --symlink /nix/store/test-appimage-run-0-init /init /app/AppRun xcb || status=1
timeout 15 "${sandbox[@]}" --symlink /nix/store/test-appimage-run-init /init /app/AppRun xcb || status=1
timeout 15 "${sandbox[@]}" --setenv PATH /bin /app/AppRun missing || status=1
exit "$status"
