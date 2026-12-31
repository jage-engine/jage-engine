// Integer hashes of lattice cells: bit-identical on every GPU and exact at any cell, unlike a float product's fraction.
module cell_hash;

// PCG
// source: reed2021
public uint pcg_hash(uint v) {
    uint s = v * 747796405u + 2891336453u;
    uint w = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
    return (w >> 22u) ^ w;
}
// a cell's value in [0, 1) for a seed
// source: own, manual 07 "Cell hashes"
public float hash_cell(uint2 cell, uint seed) { return float(pcg_hash(cell.x + pcg_hash(cell.y + pcg_hash(seed))) >> 8u) * (1.0 / 16777216.0); }
