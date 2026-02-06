# Runtime source dependencies

CastleVM builds the libraries into the static runtime. The archives contain their licenses.
CMake checks SHA-256 before extraction. Reproduce the pins with GNU tar.

```sh
curl -fLsS -o mbedtls.tar.bz2 https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2
echo 'bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b  mbedtls.tar.bz2' | sha256sum -c
tar xf mbedtls.tar.bz2
tar -C mbedtls-3.6.8 --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -czf mbedtls-3.6.8.tar.gz LICENSE include library
curl -fLsS -o llhttp-9.5.0.tar.gz https://codeload.github.com/nodejs/llhttp/tar.gz/refs/tags/release/v9.5.0
```

Mbed TLS 3.6.8 is used under Apache-2.0. llhttp 9.5.0 is MIT licensed.
