#!/bin/sh
# Writes chain.p12, chain-root.der, chain-intermediate.der and chain-leaf.sha256 of this folder: a root, an intermediate it issued and a leaf the intermediate issued.
# chain.p12 holds the leaf, its key and the intermediate, not the root; its password is jage-test. Each run makes new keys; no CA key is kept.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
printf 'basicConstraints=critical,CA:TRUE\nkeyUsage=critical,keyCertSign,cRLSign\nsubjectKeyIdentifier=hash\n' > root.ext
printf 'basicConstraints=critical,CA:TRUE,pathlen:0\nkeyUsage=critical,keyCertSign,cRLSign\nsubjectKeyIdentifier=hash\nauthorityKeyIdentifier=keyid\n' > intermediate.ext
printf 'basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\nsubjectAltName=DNS:localhost,IP:127.0.0.1\nsubjectKeyIdentifier=hash\nauthorityKeyIdentifier=keyid\n' > leaf.ext
openssl genrsa -out root.key 2048 2>/dev/null
openssl req -new -key root.key -subj "/CN=JAGE test chain root" -out root.csr
openssl x509 -req -in root.csr -signkey root.key -sha256 -days 36500 -set_serial 1 -extfile root.ext -out root.pem 2>/dev/null
openssl genrsa -out intermediate.key 2048 2>/dev/null
openssl req -new -key intermediate.key -subj "/CN=JAGE test chain intermediate" -out intermediate.csr
openssl x509 -req -in intermediate.csr -CA root.pem -CAkey root.key -sha256 -days 36500 -set_serial 2 -extfile intermediate.ext -out intermediate.pem 2>/dev/null
openssl genrsa -out leaf.key 2048 2>/dev/null
openssl req -new -key leaf.key -subj "/CN=localhost" -out leaf.csr
openssl x509 -req -in leaf.csr -CA intermediate.pem -CAkey intermediate.key -sha256 -days 36500 -set_serial 3 -extfile leaf.ext -out leaf.pem 2>/dev/null
openssl verify -CAfile root.pem -untrusted intermediate.pem leaf.pem > /dev/null
openssl pkcs12 -export -inkey leaf.key -in leaf.pem -certfile intermediate.pem -name localhost -keypbe PBE-SHA1-3DES -certpbe PBE-SHA1-3DES -macalg sha1 -passout pass:jage-test -out "$here/chain.p12"
openssl x509 -in root.pem -outform DER -out "$here/chain-root.der"
openssl x509 -in intermediate.pem -outform DER -out "$here/chain-intermediate.der"
openssl x509 -in leaf.pem -outform DER | shasum -a 256 | cut -c1-64 > "$here/chain-leaf.sha256"
