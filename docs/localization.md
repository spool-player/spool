# Localization

Spool ships `i18n/spool_en_US.ts`, `i18n/spool_en_GB.ts`, and
`i18n/spool_en_AU.ts`. CMake compiles them with Qt Linguist's `lrelease` and
embeds them in the core under `:/i18n/spool_<locale>.qm`, including in the native
test bundles.

`LocalizationManager` accepts dash or underscore locale tags and exposes
canonical `en-US`, `en-GB`, and `en-AU` tags. Unsupported or empty selections
resolve to `en-US`; system mode resolves the operating system's locale through
the same supported set. Only languages with a shipped catalog appear in settings.

Source text is British English, `-ize` endings included, so one build never
mixes "Favourite" with "Favorite". These are source-based catalogs, keyed by
context (the QML file or C++ class name) and source text. A catalog needs only
what differs from the source:

- every count: `qsTr("%n downloads", "", count)` with a `numerus="yes"` message
  and two `<numerusform>` entries, in **all three** catalogs, since the source
  text has no singular;
- in `en_US`, every string with a British spelling ("colour", "favourite",
  "programme", "grey", "centre", "cancelled"). The other two carry the same
  messages with the source spelling, which keeps the files comparable.

A wrapped string with no entry shows its source text. Setting titles,
descriptions and choices are written once in `SettingsSchema.cpp` and read
through `settingText()` (context `SettingsSchema`). Text the app builds once,
such as the settings list, takes a new language after a restart.

Much UI copy is still literal English. Wrap a page's strings when working on it.

The `localization-manager` traditional test selector verifies all three embedded
catalogs, their singular and plural forms and spelling, locale normalization and
persistence, system fallback, engine updates, signal delivery, and translator
cleanup across repeated switches and destruction.
It uses an isolated temporary settings directory and needs no visible window.
