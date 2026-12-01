# Localization

Spool ships `i18n/spool_en_US.ts`, `i18n/spool_en_GB.ts`, and
`i18n/spool_en_AU.ts`. CMake compiles them with Qt Linguist's `lrelease` and
embeds them in the core under `:/i18n/spool_<locale>.qm`, including in the native
test bundles.

`LocalizationManager` accepts dash or underscore locale tags and exposes
canonical `en-US`, `en-GB`, and `en-AU` tags. Unsupported or empty selections
resolve to `en-US`; system mode resolves the operating system's locale through
the same supported set. Only languages with a shipped catalog appear in settings.

All three English catalogs contain the same 32 translated messages. British and
Australian English share the source spelling for these messages, so they contain
the translations rather than empty contexts: Qt cannot install an empty catalog.
These are source-based catalogs; message IDs are metadata, not `qsTrId` lookup keys.
The `PlayerSeekBar` context covers the current `qsTr("Ends at %1")` call and
preserves its placeholder. The older `app` context is retained, but most current
UI copy is still literal English; complete UI translation requires wrapping that
copy in translation calls and refreshing the catalogs with `lupdate`.

The `localization-manager` traditional test selector verifies all three embedded
catalogs, locale normalization and persistence, system fallback, engine updates,
signal delivery, and translator cleanup across repeated switches and destruction.
It uses an isolated temporary settings directory and needs no visible window.
