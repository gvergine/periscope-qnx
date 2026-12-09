# Periscope brand assets

The Periscope mark is the letter P drawn as a periscope. Its lens holds three trace rows, and the amber row is the failing call you found. At 16–32 px the grey rows drop out and only the amber row stays.

## Colours

| Name | Hex | Use |
| --- | --- | --- |
| Ink | `#12161C` | Mark, wordmark, app-icon background |
| Teal | `#0E7490` | Links and UI accent |
| Amber | `#F59E0B` | The found row; failures in the GUI |
| Grey (light bg) | `#9CA3AF` | Trace rows on light backgrounds |
| Grey (dark bg) | `#6B7280` | Trace rows on dark backgrounds |

Wordmark font: Space Grotesk Bold (SIL Open Font License). In the SVGs it is converted to outlines, so no font is needed.

## Files

| File | Use |
| --- | --- |
| `svg/mark.svg`, `svg/mark-on-dark.svg` | The mark alone, for light or dark backgrounds |
| `svg/mark-small.svg` | Mark for 16–32 px (no grey rows) |
| `svg/lockup.svg`, `svg/lockup-on-dark.svg` | Mark + "Periscope" wordmark, for README headers |
| `svg/app-icon.svg`, `svg/app-icon-small.svg` | Rounded dark tile, the app icon (small = 16–32 px) |
| `png/app-icon-<size>.png` | App icon, 16 to 1024 px (16–32 use the small variant) |
| `png/github-avatar-500.png` | Avatar for the GitHub organization or repos |
| `png/favicon-32.png` | Favicon for docs or a project site |
| `png/lockup-1200.png`, `png/lockup-on-dark-1200.png` | Lockup as PNG, transparent background |
| `windows/periscope.ico` | Windows icon, 16–256 px |
| `macos/periscope.icns` | macOS icon, 16–1024 px |
| `linux/hicolor/...` | Freedesktop icon theme layout (PNG sizes + scalable SVG) |

## Where each file goes

**Both repos**

- Put the folder at `assets/brand/` in each repo.
- README header: `<img src="assets/brand/svg/lockup.svg" alt="Periscope" height="64">`. For GitHub dark mode, use a `<picture>` element with `lockup-on-dark.svg` as the `prefers-color-scheme: dark` source.
- Repo social preview (Settings → General → Social preview): use `png/lockup-1200.png` on a light background.

**periscope-gui (Qt 6, CMake, CPack)**

- Window icon: add `svg/app-icon.svg` to a Qt resource file and call `QApplication::setWindowIcon(QIcon(":/brand/app-icon.svg"))`.
- Windows executable icon: an `app.rc` file with `IDI_ICON1 ICON "assets/brand/windows/periscope.ico"`, added to the `qt_add_executable` sources.
- Windows installer (CPack NSIS): `set(CPACK_NSIS_MUI_ICON "${CMAKE_SOURCE_DIR}/assets/brand/windows/periscope.ico")` and the same for `CPACK_NSIS_MUI_UNIICON`.
- macOS app bundle: set `MACOSX_BUNDLE_ICON_FILE periscope.icns`, add `macos/periscope.icns` to the sources, and mark it with `MACOSX_PACKAGE_LOCATION Resources`.
- macOS `.dmg` (CPack DragNDrop): `set(CPACK_PACKAGE_ICON "${CMAKE_SOURCE_DIR}/assets/brand/macos/periscope.icns")`.
- Linux `.deb`: install `linux/hicolor/` to `share/icons/hicolor/` and add a `periscope.desktop` file with `Icon=periscope`.

**periscope-qnx**

- Only the README header and social preview; nothing is built into the target binaries.
