"""Coast heightfield for the boat and surf. Run engine/assets/tests/make_fixtures.py --write."""
from functools import lru_cache


SEA = 48.8284187


def smooth(a, b, x):
    t = max(0, min(1, (x - a) / (b - a)))
    return t * t * (3 - 2 * t)


def coast(noise):
    @lru_cache(maxsize=1024)
    def height(x, z):
        # The boat heads west along z = -44. The south shore curves into a bay.
        bay = 1 - smooth(0, 116, abs(z - 85))
        shore = 110 - 65 * bay + 9 * noise(0.5, z / 45, 70) + 3 * noise(1.5, z / 17, 71)
        inland = min(shore - x, 185 - z + 24 * noise(x / 77, 0.5, 72))
        shelf = smooth(-128, -16, inland)
        beach = max(-20, min(34, inland)) * 0.095
        cliff = (1 - smooth(12, 55, abs(z + 147))) * smooth(0, 11, inland)
        hills = 12 + 11 * noise(x / 100, z / 95, 73) + 4 * noise(x / 39, z / 36, 74)
        relief = 0.3 * noise(x / 12, z / 14, 75) + 0.08 * noise(x / 4, z / 3, 76)
        return SEA + beach - 29 * (1 - shelf) + 12 * cliff + hills * smooth(15, 123, inland) + relief

    def sample(x, z):
        # Match the world stage's 32 m edges to within one height unit.
        a, b = x // 32 * 32, z // 32 * 32
        u, v = (x - a) / 32, (z - b) / 32
        h = height(x, z)
        edge = max(abs(x), abs(z))
        if edge > 224:
            low = (1 - u) * height(a, b) + u * height(a + 32, b)
            high = (1 - u) * height(a, b + 32) + u * height(a + 32, b + 32)
            h += ((1 - v) * low + v * high - h) * smooth(224, 256, edge)
        return round(h * 65535 / 1000)

    for z in range(256, -257, -2):
        yield [sample(x, z) for x in range(-256, 257, 2)]
