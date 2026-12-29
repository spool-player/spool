#!/bin/bash
# AppRun sources this before changing the environment. Host tools execute it
# through their own names on PATH. Keep unset and empty values distinct.
variables=(
  PATH LD_LIBRARY_PATH SPOOL_ELF_LOADER SPOOL_ELF_LIBRARY_PATH LOCALE_ARCHIVE
  __EGL_VENDOR_LIBRARY_DIRS LIBVA_DRIVERS_PATH VDPAU_DRIVER_PATH
  ALSA_CONFIG_DIR ALSA_CONFIG_PATH ALSA_PLUGIN_DIR SPA_PLUGIN_DIR PIPEWIRE_MODULE_DIR PIPEWIRE_CONFIG_DIR
  XLOCALEDIR QT_PLUGIN_PATH QT_QPA_PLATFORM_PLUGIN_PATH QML2_IMPORT_PATH QML_IMPORT_PATH
  QT_QPA_PLATFORM QT_QPA_PLATFORMTHEME QT_DEBUG_PLUGINS QT_LOGGING_RULES
  QT_SHADER_CACHE_PATH QML_DISK_CACHE_PATH QSG_RHI_HDR LANG LC_CTYPE LC_NUMERIC
)
if [[ "${BASH_SOURCE[0]}" != "$0" ]]; then
  for key in "${variables[@]}"; do
    if [[ -v $key ]]; then
      export "SPOOL_HOST_$key=${!key}"
    else
      unset "SPOOL_HOST_$key"
    fi
  done
  return
fi

for key in "${variables[@]}"; do
  saved="SPOOL_HOST_$key"
  if [[ -v $saved ]]; then
    export "$key=${!saved}"
    unset "$saved"
  else
    unset "$key"
  fi
done
exec "${0##*/}" "$@"
