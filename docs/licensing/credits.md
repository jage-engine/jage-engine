# Pictures, test data and fonts

[The inventory](assets.tsv) gives each file's path, Git blob ID, licence and source. The ID identifies the exact reviewed bytes. A file with different bytes needs a fresh review. A missing grant is marked `NOASSERTION`. An asset marked proprietary in its own project is marked `LicenseRef-Proprietary`. Both stop publication.

## Engine fixtures

The engine licence (Apache-2.0) covers these original drawings, sounds, meshes and generated inputs.

- The Scene gizmo picture shows the editor's procedural badges and wire shapes over a courtyard of boxes and a cylinder from the editor tests.
- The Game View badge has an orange centre and a dark rim. At each pixel centre of a 16 by 16 square the squared distance to its centre selects orange below 27, brown below 55 and transparent elsewhere. The six Game View reference frames draw this badge. The two loading test squares are solid blue and magenta.
- The collider meshes each hold the same two unit cubes, one on either side of the gap. The paint test uses a unit cube exported by JAGE. The cutscene beacon uses seven boxes on two joints. Its chime is a 660 Hz sine at 48 kHz with a squared sine envelope over 14,400 samples and a peak scale of 14,500.
- [The fixture generator](../../engine/assets/tests/make_fixtures.py) checks the sky strip, coast, three sprites and a small CFF font. Its drawings and height fields start from numbers alone. The world stage stores heights from the generated coast. The 2d gallery picture shows the template at frame 60.

## Infinite, 3D Head Scan

[Lee Perry-Smith, Infinite Realities](http://www.ir-ltd.net/), 2010. Based on work at [Triplegangers](https://www.triplegangers.com/). [Creative Commons Attribution 3.0 Unported](https://creativecommons.org/licenses/by/3.0/).

The [source set](https://github.com/mrdoob/three.js/tree/dev/examples/models/gltf/LeePerrySmith) supplies the mesh, colour, specular and tangent-space normal maps in [the renderer fixture](../../engine/renderer/tests/fixtures/skin/LeePerrySmith/). The [original credit](../../engine/renderer/tests/fixtures/skin/LeePerrySmith/LeePerrySmith_License.txt) travels with them. JAGE scales the head to 0.23 m and derives surface smoothness from the specular map when it renders the demo.

## Back arrow

[Twemoji](https://github.com/jdecked/twemoji), U+25C0, copyright Twitter, Inc. and other contributors. [Creative Commons Attribution 4.0 International](https://creativecommons.org/licenses/by/4.0/).

The [test picture](../../engine/ui/tests/fixtures/pictures/back-arrow.png) adds a dark outline. The [reference frame](../../engine/ui/tests/ref/picture-edges.rgba) renders that version at two sizes. See the [credit beside the picture](../../engine/ui/tests/fixtures/pictures/LICENSE-Twemoji.txt).

## JPEG quality scale

For the quality scale of the JPEG writer, this software is based in part on the work of the Independent JPEG Group.
JAGE implements the [published scaling and rounding equations](https://dfrws.org/sites/default/files/session-files/2008_USA_paper-using_jpeg_quantization_tables_to_identify_imagery_processed_by_software.pdf#page=3)
from Kornblum (2008), equations 1 and 2, using the example tables in [ITU-T T.81, Annex K](https://www.w3.org/Graphics/JPEG/itu-t81.pdf#page=147).
The [usage guide](https://github.com/libjpeg-turbo/ijg/blob/main/usage.txt) describes the quality setting.
The [README](https://github.com/libjpeg-turbo/ijg/blob/main/README) gives the terms for distributing the group's code and derivatives.
JAGE's writer contains no code from that library.

## Other materials

- [Fuzz fonts](../../tools/fuzz/seeds/font/NOTICE.txt) include original test data and subsets of the test fonts. The copyright notices and licence texts beside them identify the originals and the changes.
- [Sound recordings](../../engine/audio/content/content.manifest.json) name each creator, recording, alteration and licence. The room responses are generated from the room descriptions.
- [The credit of the leaf sheet](third-party/leaf-sheet-CC0-1.0.txt) identifies the source photographs. [Geodesic test data](../../engine/geo/tests/fixtures/README.md) and [Unicode data](third-party/Unicode-3.0.txt) carry their own terms.
- `LicenseRef-JAGE-Pictures` covers the pictures of the README in `.github/images` and of the guides in `docs/guides/pictures`. The README's show games and scenes of SilentFuture, some with licensed artwork; the guides' show the editor with projects made from the templates. All are outside Apache-2.0. You may show them unchanged when you write about JAGE. Do not take artwork out of them.
- `LicenseRef-JAGE-Logo` covers the logo artwork in the [logo kit](../../templates/logo-kit/README.md), the [brand set](../../engine/platform/icon/brand/README.md) and the icons and splash images made from it. Apache-2.0 excludes that artwork. The figure of the templates `game` and `coop` is Apache-2.0 and shows the logo on its shirt, for which the logo's own terms hold. The licence for the tagline typeface travels with both sets.

See also [what the build downloads](downloads.md).
