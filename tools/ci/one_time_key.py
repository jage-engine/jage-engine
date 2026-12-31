#!/usr/bin/env python3
"""An Ed25519 key that lives as long as one job: new_seed() makes it, public_key(seed) derives its public half (RFC 8032, section 5.1.5).
The caller keeps the seed in its own memory and the environment of the one command that signs. Import only."""
import hashlib
import secrets

P = 2 ** 255 - 19
D = -121665 * pow(121666, P - 2, P) % P
SQRT_M1 = pow(2, (P - 1) // 4, P)


def _add(p, q):
    x1, y1, z1, t1 = p
    x2, y2, z2, t2 = q
    a = (y1 - x1) * (y2 - x2) % P
    b = (y1 + x1) * (y2 + x2) % P
    c = 2 * t1 * t2 * D % P
    d = 2 * z1 * z2 % P
    e, f, g, h = b - a, d - c, d + c, b + a
    return (e * f % P, g * h % P, f * g % P, e * h % P)


def _base():
    y = 4 * pow(5, P - 2, P) % P
    xx = (y * y - 1) * pow(D * y * y + 1, P - 2, P) % P
    x = pow(xx, (P + 3) // 8, P)
    if (x * x - xx) % P:
        x = x * SQRT_M1 % P
    if x & 1:
        x = P - x
    return (x, y, 1, x * y % P)


def public_key(seed):
    """the Ed25519 public key of a 32-byte seed (RFC 8032, section 5.1.5)"""
    h = hashlib.sha512(seed).digest()
    a = int.from_bytes(h[:32], "little")
    a = (a & ((1 << 254) - 8)) | (1 << 254)
    q, p = (0, 1, 1, 0), _base()
    while a:
        if a & 1:
            q = _add(q, p)
        p = _add(p, p)
        a >>= 1
    x, y, z, _ = q
    zi = pow(z, P - 2, P)
    x, y = x * zi % P, y * zi % P
    return (y | ((x & 1) << 255)).to_bytes(32, "little")


def new_seed():
    return secrets.token_bytes(32)
