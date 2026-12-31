# Test data of engine/geo

| File | Source | Licence |
|---|---|---|
| `GeodTest-short.dat.gz` | C. F. F. Karney, "Test set for geodesics" (2010), the short subset GeodTest-short.dat.gz from https://sourceforge.net/projects/geographiclib/files/testdata/ (downloaded 2026-10-20, 803 843 bytes, unchanged): 10 000 WGS84 geodesics, 2000 random and 1000 of each of the categories nearly antipodal, short, one end near a pole, both ends near opposite poles, nearly meridional, nearly equatorial, between vertices, ending close to vertices. The full set of 500 000 is zenodo record 32156 (doi 10.5281/zenodo.32156). | CC0 (zenodo record 32156) |

Each line: lat1 lon1 azi1 lat2 lon2 azi2 s12 a12 m12 S12 (degrees, metres, square metres). `geo.testset` and `jage geo test-set` read it (manual chapter 18).
