# JAGE brand set

The engine's logo files, copied unchanged. The dark wordmark comes from the folder `brand/` of the JAGE website's repository at commit `dd5542e4`, the other files from the folder `assets/brand/` of the repository that holds the brand, at commit `21bb5550` (the last commit that touched it; HEAD was `efdd5ea2` when they were copied). Those folders stay the source of truth: a change there is copied here unchanged, then `jage app-icon` writes the generated files beside this folder.

| File | Use in the engine |
|---|---|
| `jage-logo-mark-flat.svg` | The `{ J }` mark on its dark plate: every size of the app icon (`png/jage-<size>.png`, `jage.icns`, `jage.ico`, the embedded table); the brand set calls it readable down to 32 px, at 16 px the J is 4 by 6 pixels |
| `jage-wordmark-flat-dark.svg` | The splash's engine logo for dark backgrounds (`LightOnDark`), drawn without its plate: white letters with a blue edge on their left and a pink one on their right, each letter in one piece |
| `jage-logo-flat-light.svg` | The splash's engine logo for light backgrounds (`DarkOnLight`), with the tagline, drawn without its plate |
| `OFL-TitilliumWeb.txt` | SIL Open Font License 1.1 of Titillium Web, the tagline's typeface |

The letterforms and braces are original vector work. The tagline of the light logo is Titillium Web converted to paths, so the files carry no font; the OFL travels with them. `jage app-icon` removes the element `<rect id="background">` for the splash logos (the brand set's rule for a transparent logo) and keeps the plate for the app icon. iOS and Android's adaptive icon mask its corners; macOS (the `.icns` and the Dock icon) and Windows show the square plate as it is.
