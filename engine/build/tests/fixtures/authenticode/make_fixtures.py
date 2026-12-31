#!/usr/bin/env python3
"""Writes the Authenticode fixtures of build.codesign (manual 28, "Platform signatures").

Every key is made fresh, used once and dropped: no private key is written, so nobody can sign
with the test anchor after this script ends. The anchor is trusted only where a test hands it
to codesign::detail::verify_windows_image; no machine or user certificate store holds it.

Output, all in this folder:
  anchor.cer        the test anchor, a self-signed CA certificate (DER)
  anchor.crl        the anchor's revocation list: "JAGE revoked signer" revoked at REVOKED_AT, after the timestamps' GEN_TIME
  unsigned.exe      a 1 KiB PE32+ image (xor eax, eax; ret)
  signed.exe        signed by "JAGE test signer" (issued by the anchor, no revocation address), no timestamp
  timestamped.exe   the same signer with an RFC 3161 timestamp of "JAGE test timestamp" (issued by the anchor)
  other.exe         signed by "JAGE other signer", a self-signed certificate the anchor never issued
  nested.exe        signed.exe's signature with a nested second signature of "JAGE other signer"
  badstamp.exe      the test signer with an RFC 3161 token whose imprint is not the signature's
  sha1.exe          the test signer over a SHA-1 Authenticode hash
  checked.exe       "JAGE checked signer", timestamped, revocation address CRL_URL, not on the list
  revoked.exe       "JAGE revoked signer", timestamped at GEN_TIME, revocation address CRL_URL, on the list since REVOKED_AT
CRL_URL is http://127.0.0.1:CRL_PORT/<first 16 digits of the anchor's SHA-256>.crl, which the test serves on loopback.

Needs the Python package `cryptography`. Run: python3 make_fixtures.py
"""
import datetime
import hashlib
import os
import struct
import sys

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding, rsa
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID

HERE = os.path.dirname(os.path.abspath(__file__))
NOT_BEFORE = datetime.datetime(2026, 1, 1, tzinfo=datetime.timezone.utc)
NOT_AFTER = datetime.datetime(2076, 1, 1, tzinfo=datetime.timezone.utc)
GEN_TIME = b"20261201000000Z"
REVOKED_AT = datetime.datetime(2026, 12, 2, tzinfo=datetime.timezone.utc)
CRL_PORT = 47391


def tlv(tag, content):
    n = len(content)
    if n < 0x80:
        head = bytes([n])
    else:
        raw = n.to_bytes((n.bit_length() + 7) // 8, "big")
        head = bytes([0x80 | len(raw)]) + raw
    return bytes([tag]) + head + content


def seq(*parts):
    return tlv(0x30, b"".join(parts))


def der_set(*parts):
    return tlv(0x31, b"".join(sorted(parts)))


def integer(v):
    raw = v.to_bytes(max(1, (v.bit_length() + 8) // 8), "big")
    return tlv(0x02, raw)


def oid(dotted):
    nums = [int(x) for x in dotted.split(".")]
    out = bytes([nums[0] * 40 + nums[1]])
    for n in nums[2:]:
        chunk = [n & 0x7F]
        n >>= 7
        while n:
            chunk.insert(0, 0x80 | (n & 0x7F))
            n >>= 7
        out += bytes(chunk)
    return tlv(0x06, out)


def octets(b):
    return tlv(0x04, b)


def explicit(n, content):
    return tlv(0xA0 | n, content)


NULL = b"\x05\x00"
SHA256 = seq(oid("2.16.840.1.101.3.4.2.1"), NULL)
SHA1 = seq(oid("1.3.14.3.2.26"), NULL)
RSA = seq(oid("1.2.840.113549.1.1.1"), NULL)
SIGNED_DATA = "1.2.840.113549.1.7.2"
SPC_INDIRECT_DATA = "1.3.6.1.4.1.311.2.1.4"
TST_INFO = "1.2.840.113549.1.9.16.1.4"
NESTED_SIGNATURE = "1.3.6.1.4.1.311.2.4.1"


def attribute(type_oid, value):
    return seq(oid(type_oid), der_set(value))


def make_key():
    return rsa.generate_private_key(public_exponent=65537, key_size=2048)


def make_cert(name, key, issuer_name, issuer_key, serial, ca=False, eku=None, crl_url=None):
    subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, name)])
    issuer = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, issuer_name)])
    b = (x509.CertificateBuilder().subject_name(subject).issuer_name(issuer).public_key(key.public_key())
         .serial_number(serial).not_valid_before(NOT_BEFORE).not_valid_after(NOT_AFTER)
         .add_extension(x509.BasicConstraints(ca=ca, path_length=None), critical=True)
         .add_extension(x509.KeyUsage(digital_signature=not ca, content_commitment=False, key_encipherment=False, data_encipherment=False,
                                      key_agreement=False, key_cert_sign=ca, crl_sign=ca, encipher_only=False, decipher_only=False), critical=True)
         .add_extension(x509.SubjectKeyIdentifier.from_public_key(key.public_key()), critical=False))
    if eku is not None:
        b = b.add_extension(x509.ExtendedKeyUsage([eku]), critical=eku == ExtendedKeyUsageOID.TIME_STAMPING)
    if crl_url is not None:
        point = x509.DistributionPoint(full_name=[x509.UniformResourceIdentifier(crl_url)], relative_name=None, reasons=None, crl_issuer=None)
        b = b.add_extension(x509.CRLDistributionPoints([point]), critical=False)
    return b.sign(issuer_key, hashes.SHA256())


def der(cert):
    return cert.public_bytes(serialization.Encoding.DER)


def issuer_and_serial(cert):
    return seq(cert.issuer.public_bytes(), integer(cert.serial_number))


def sign_rsa(key, data, digest=hashes.SHA256):
    return key.sign(data, padding.PKCS1v15(), digest())


def pe_image():
    # PE32+ headers at 0x40, one .text section at file offset 0x200, 0x400 bytes in all
    image = bytearray(0x400)
    image[0:2] = b"MZ"
    struct.pack_into("<I", image, 0x3C, 0x40)
    image[0x40:0x44] = b"PE\0\0"
    struct.pack_into("<HHIIIHH", image, 0x44, 0x8664, 1, 0, 0, 0, 0xF0, 0x0022)
    opt = 0x58
    struct.pack_into("<HBBIIIII", image, opt, 0x20B, 14, 0, 0x200, 0, 0, 0x1000, 0x1000)
    struct.pack_into("<QIIHHHHHHIIIIHHQQQQII", image, opt + 24, 0x140000000, 0x1000, 0x200, 6, 0, 0, 0, 6, 0, 0, 0x2000, 0x200, 0,
                     3, 0x8160, 0x100000, 0x1000, 0x100000, 0x1000, 0, 16)
    section = opt + 0xF0
    struct.pack_into("<8sIIIIIIHHI", image, section, b".text", 0x10, 0x1000, 0x200, 0x200, 0, 0, 0, 0, 0x60000020)
    image[0x200:0x203] = b"\x31\xC0\xC3"
    return bytes(image)


CHECKSUM = 0x58 + 64
SECURITY_ENTRY = 0x58 + 112 + 4 * 8


def authenticode_hash(image, algorithm=hashlib.sha256):
    return algorithm(image[:CHECKSUM] + image[CHECKSUM + 4:SECURITY_ENTRY] + image[SECURITY_ENTRY + 8:]).digest()


def timestamp_token(signature, tsa_cert, tsa_key, imprint_of=None):
    imprint = hashlib.sha256(signature if imprint_of is None else imprint_of).digest()
    tst = seq(integer(1), oid("1.3.6.1.4.1.311.97.1.1"), seq(SHA256, octets(imprint)), integer(0x5F1F0001),
              tlv(0x18, GEN_TIME))
    ess = seq(seq(seq(octets(hashlib.sha256(der(tsa_cert)).digest()))))
    attrs = [attribute("1.2.840.113549.1.9.3", oid(TST_INFO)), attribute("1.2.840.113549.1.9.4", octets(hashlib.sha256(tst).digest())),
             attribute("1.2.840.113549.1.9.16.2.47", ess)]
    signed_attrs = der_set(*attrs)
    signer = seq(integer(1), issuer_and_serial(tsa_cert), SHA256, b"\xA0" + signed_attrs[1:], RSA, octets(sign_rsa(tsa_key, signed_attrs)))
    data = seq(integer(3), der_set(SHA256), seq(oid(TST_INFO), explicit(0, octets(tst))), b"\xA0" + tlv(0x30, der(tsa_cert))[1:], der_set(signer))
    return seq(oid(SIGNED_DATA), explicit(0, data))


def signature_of(image, cert, key, tsa=None, nested=None, sha1=False, bad_imprint=False):
    """The ContentInfo of an Authenticode signature: tsa is (cert, key), nested a ContentInfo carried as the nested second signature."""
    digest_id, digest_fn, sign_hash = (SHA1, hashlib.sha1, hashes.SHA1) if sha1 else (SHA256, hashlib.sha256, hashes.SHA256)
    obsolete = "<<<Obsolete>>>".encode("utf-16-be")
    pe_data = seq(tlv(0x03, b"\x00"), explicit(0, tlv(0xA2, tlv(0x80, obsolete))))
    content = seq(seq(oid("1.3.6.1.4.1.311.2.1.15"), pe_data), seq(digest_id, octets(authenticode_hash(image, digest_fn))))
    content_value = content[2:] if content[1] < 0x80 else content[2 + (content[1] & 0x7F):]
    attrs = [attribute("1.2.840.113549.1.9.3", oid(SPC_INDIRECT_DATA)), attribute("1.3.6.1.4.1.311.2.1.12", seq()),
             attribute("1.3.6.1.4.1.311.2.1.11", seq(oid("1.3.6.1.4.1.311.2.1.21"))),
             attribute("1.2.840.113549.1.9.4", octets(digest_fn(content_value).digest()))]
    signed_attrs = der_set(*attrs)
    signature = sign_rsa(key, signed_attrs, sign_hash)
    unsigned = []
    if tsa is not None:
        unsigned.append(attribute("1.3.6.1.4.1.311.3.3.1", timestamp_token(signature, *tsa, imprint_of=signature + b"\x00" if bad_imprint else None)))
    if nested is not None:
        unsigned.append(attribute(NESTED_SIGNATURE, nested))
    unsigned_attrs = tlv(0xA1, b"".join(sorted(unsigned))) if unsigned else b""
    signer = seq(integer(1), issuer_and_serial(cert), digest_id, b"\xA0" + signed_attrs[1:], RSA, octets(signature), unsigned_attrs)
    data = seq(integer(1), der_set(digest_id), seq(oid(SPC_INDIRECT_DATA), explicit(0, content)), b"\xA0" + tlv(0x30, der(cert))[1:], der_set(signer))
    return seq(oid(SIGNED_DATA), explicit(0, data))


def sign_image(image, cert, key, **options):
    pkcs7 = signature_of(image, cert, key, **options)
    pkcs7 += b"\0" * (-len(pkcs7) % 8)
    blob = struct.pack("<IHH", 8 + len(pkcs7), 0x0200, 0x0002) + pkcs7
    out = bytearray(image)
    struct.pack_into("<II", out, SECURITY_ENTRY, len(image), len(blob))
    return bytes(out) + blob


def write(name, data):
    with open(os.path.join(HERE, name), "wb") as f:
        f.write(data)


def main():
    root_key, leaf_key, tsa_key, other_key, revoked_key, checked_key = (make_key() for _ in range(6))
    root = make_cert("JAGE test anchor", root_key, "JAGE test anchor", root_key, 1, ca=True)
    crl_url = f"http://127.0.0.1:{CRL_PORT}/{hashlib.sha256(der(root)).hexdigest()[:16]}.crl"
    leaf = make_cert("JAGE test signer", leaf_key, "JAGE test anchor", root_key, 2, eku=ExtendedKeyUsageOID.CODE_SIGNING)
    tsa = make_cert("JAGE test timestamp", tsa_key, "JAGE test anchor", root_key, 3, eku=ExtendedKeyUsageOID.TIME_STAMPING)
    other = make_cert("JAGE other signer", other_key, "JAGE other signer", other_key, 4, eku=ExtendedKeyUsageOID.CODE_SIGNING)
    revoked = make_cert("JAGE revoked signer", revoked_key, "JAGE test anchor", root_key, 5, eku=ExtendedKeyUsageOID.CODE_SIGNING, crl_url=crl_url)
    checked = make_cert("JAGE checked signer", checked_key, "JAGE test anchor", root_key, 6, eku=ExtendedKeyUsageOID.CODE_SIGNING, crl_url=crl_url)
    crl = (x509.CertificateRevocationListBuilder().issuer_name(root.subject).last_update(REVOKED_AT).next_update(NOT_AFTER)
           .add_revoked_certificate(x509.RevokedCertificateBuilder().serial_number(5).revocation_date(REVOKED_AT).build())
           .add_extension(x509.CRLNumber(1), critical=False).sign(root_key, hashes.SHA256()))
    image = pe_image()
    write("anchor.cer", der(root))
    write("anchor.crl", crl.public_bytes(serialization.Encoding.DER))
    write("unsigned.exe", image)
    write("signed.exe", sign_image(image, leaf, leaf_key))
    write("timestamped.exe", sign_image(image, leaf, leaf_key, tsa=(tsa, tsa_key)))
    write("other.exe", sign_image(image, other, other_key))
    write("nested.exe", sign_image(image, leaf, leaf_key, nested=signature_of(image, other, other_key)))
    write("badstamp.exe", sign_image(image, leaf, leaf_key, tsa=(tsa, tsa_key), bad_imprint=True))
    write("sha1.exe", sign_image(image, leaf, leaf_key, sha1=True))
    write("checked.exe", sign_image(image, checked, checked_key, tsa=(tsa, tsa_key)))
    write("revoked.exe", sign_image(image, revoked, revoked_key, tsa=(tsa, tsa_key)))
    for name, cert in (("signer", leaf), ("other", other), ("checked", checked)):
        spki = cert.public_key().public_bytes(serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)
        print(f"{name} key {hashlib.sha256(spki).hexdigest()}")
    print(f"authenticode hash {authenticode_hash(image).hex().upper()}")
    print(f"revocation list {crl_url}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
