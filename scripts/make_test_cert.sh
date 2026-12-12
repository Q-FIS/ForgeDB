#!/usr/bin/env bash

set -euo pipefail

mkdir -p certs

# Generate test CA
openssl req -x509 -newkey rsa:2048 \
    -keyout certs/test-ca-key.pem \
    -out certs/test-ca.pem \
    -days 365 \
    -nodes \
    -subj "/CN=ForgeDB Test CA" \
    -addext "basicConstraints=critical,CA:TRUE" \
    -addext "keyUsage=critical,keyCertSign,cRLSign"

# Generate server private key and CSR
openssl req -newkey rsa:2048 \
    -keyout certs/server-key.pem \
    -out certs/server.csr \
    -nodes \
    -subj "/CN=localhost"

# Server certificate extensions
cat > certs/server.ext <<EOF
basicConstraints=critical,CA:FALSE
keyUsage=critical,digitalSignature,keyEncipherment
subjectAltName=DNS:localhost,IP:127.0.0.1
extendedKeyUsage=serverAuth
EOF

# Sign server certificate using test CA
openssl x509 -req \
    -in certs/server.csr \
    -CA certs/test-ca.pem \
    -CAkey certs/test-ca-key.pem \
    -CAcreateserial \
    -out certs/server-cert.pem \
    -days 365 \
    -sha256 \
    -extfile certs/server.ext

rm certs/server.csr certs/server.ext certs/test-ca.srl

echo "Test TLS certificates generated in certs/"