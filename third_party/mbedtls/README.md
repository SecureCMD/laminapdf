# TF-PSA-Crypto (Mbed TLS)

- Upstream: https://github.com/Mbed-TLS/mbedtls (the `tf-psa-crypto` folder of the release archive)
- Version: Mbed TLS 4.3.0
- Licence: Apache-2.0 (chosen from Apache-2.0 OR GPL-2.0-or-later), see [LICENSE](LICENSE)

Used only to check signature values: RSA PKCS#1 v1.5, RSA-PSS and ECDSA on P-256, P-384 and P-521.
`leyenda_crypto_config.h` selects those mechanisms. The library sources (`core`, `drivers/builtin`, `extras`,
`platform`, `utilities`, `dispatch`) and headers (`include`, `drivers/builtin/include`, `drivers/pqcp/include`)
are included; tests, programs, documentation, build scripts and the post-quantum sources are not.

## Local modifications

None.
