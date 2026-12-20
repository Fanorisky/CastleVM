# CastleVM dan API host

[English](../runtime.md) · [Panduan utama](../../README.md)

CastleVM menjalankan bytecode Rook dan dapat disematkan dalam aplikasi C atau C++. Build mandiri hanya memerlukan CMake 3.20 atau yang lebih baru serta toolchain C++20. Perintah berikut memakai Ninja di Linux.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 2
ctest --test-dir build --output-on-failure
build/examples/castle_assemble build/hello.rbc
build/castlevm build/hello.rbc
```

Untuk program dengan grafis, audio, atau input, gunakan [Castrel Engine](https://github.com/Fanorisky/CastrelEngine). VM mandiri tidak memerlukan SDL atau libpng.

## Dari source sampai executable

1. Lexer membentuk token dengan lokasi file, baris, dan kolom. Parser recursive descent membangun AST dan menerapkan prioritas operator.
2. Compiler memuat seluruh modul yang dijangkau, mengumpulkan signature, lalu menyusun layout field dan tabel method virtual. Override mempertahankan indeks method induknya.
3. Compiler memeriksa tipe saat menurunkan ekspresi ke instruksi register. Setiap register memiliki tipe statis. Konversi integer ke float menggunakan instruksi tersendiri.
4. Verifier memeriksa signature, tipe operand, register tujuan, indeks tabel, target cabang, dan inisialisasi register pada semua jalur yang dapat dicapai.
5. CastleVM menjalankan instruksi tersebut secara langsung. Backend C menghasilkan fungsi C per fungsi Rook, operasi aritmetika, label, percabangan, dan pemanggilan melalui tabel method. Executable native tidak memuat interpreter bytecode.

Kode [compiler Rook](https://github.com/Fanorisky/RookLang/tree/main/src/compiler) berada di repositori terpisah. Di sini, [src/vm](../../src/vm) berisi interpreter dan [src/runtime](../../src/runtime) berisi runtime bersama. [builtins.inc](../../include/rook/builtins.inc) menjadi sumber urutan ID serta signature builtin.

## Format RBC v3

Header delapan byte adalah `52 42 43 00 03 00 00 00`. Angka multibyte menggunakan little-endian. Setelah header ada indeks entry, tabel nama file, string literal, kelas, fungsi, dan deklarasi eksternal. Tabel menyimpan panjang unsigned 32-bit sebelum isinya. String memakai panjang byte dan data tanpa terminator. Nama file source di metadata dapat berupa path absolut dari lingkungan build.

Setiap fungsi membawa nama, hasil, jumlah parameter, lokasi, register bertipe, serta instruksi. Parameter menempati register awal. Method menerima `this` di r0. Instruksi berisi opcode 8-bit, lokasi tiga integer 32-bit, operand a/b/c 32-bit, immediate 64-bit, dan daftar register argumen. Immediate menyimpan angka literal, bit double, indeks tabel, atau target lompatan absolut. Daftar opcode ada di [program.hpp](../../include/rook/program.hpp) dan urutan serialisasi di [bytecode.cpp](../../src/vm/bytecode.cpp). Gunakan `rook disasm berkas.rbc` untuk melihat versi file dan instruksinya. Perintah `castlevm --version` menampilkan versi runtime serta versi RBC tertinggi yang didukungnya. Menyimpan ulang bytecode dengan `rook build lama.rbc -o baru.rbc` memakai format terbaru tanpa mengompilasi ulang logika program.

RBC v3 menambahkan instruksi `Extend` untuk mempertahankan identitas objek saat menjalankan constructor turunan. Register b memuat objek induk, immediate menunjuk kelas turunan, dan argumen berisi nilai awal field baru. Setelah memeriksa kelas objek, runtime menambahkan field dan memperbarui kelas pada objek yang sama. Register a menerima referensi tersebut dengan tipe turunan.

Loader tetap menerima RBC v2 yang mendukung interface dan tabel kontrak, serta RBC v1 tanpa metadata kontrak. RBC menggunakan urutan ID builtin yang sama antara compiler dan runtime. Gunakan versi yang sama untuk membangun dan menjalankan file. Loader membatasi ukuran tabel serta anggaran alokasi decoding. Verifikasi bukan jaminan isolasi. Gunakan source, bytecode, dan binding dari sumber tepercaya.

## Objek dan memori

Nilai runtime menggunakan `CvValue` dengan tag untuk Void, Int, Float, Bool, String, array atau objek. Semua register di frame aktif menjadi root GC. Collector mark-and-sweep menelusuri isi array dan field kelas dengan worklist, sehingga dapat membersihkan siklus. Nilai sementara dapat bertahan sampai register ditimpa atau fungsi selesai. Koleksi sinkron dipicu oleh jumlah objek heap atau pemanggilan `collect()`. Ukuran buffer gambar dan klip audio tidak termasuk `heapSize()`. Provider Castrel Engine melepas cache platform saat runtime berakhir.

Closure disimpan sebagai objek yang mengimplementasikan interface sesuai signature. Variabel yang dapat diubah bersama memakai sel di heap. Coroutine menyimpan posisi eksekusi dan variabel lokal dalam objek frame bertipe. Ketika ada coroutine yang sedang berhenti pada `yield`, hot reload menolak perubahan instruksi pada method `resume` miliknya. Perubahan layout capture juga memerlukan restart.

Kedalaman stack dibatasi 256 frame dan total 4.194.304 slot. Error runtime menyertakan stack trace untuk kedua target. Backend native memerlukan dukungan unwinding C agar exception dari runtime dapat diteruskan ke entry point.

## Menjalankan program dari C dan C++

[Contoh C](../../examples/host.c) memanggil `cv_run_file`. Untuk buffer di memori gunakan `cv_run_bytes`. Inisialisasikan `CvHost` dengan nol dan isi binding sebelum pemanggilan. Nilai kembalian API menunjukkan keberhasilan eksekusi. Hasil `main` diterima melalui argumen `result`. Jika terjadi kesalahan, tampilkan isi buffer `error`.

Pasang SDK dengan `cmake --install build --prefix "$PWD/build/sdk"`. Proyek pengguna memakai `find_package(CastleVM 1.1 CONFIG REQUIRED)` dan menautkan target `CastleVM::castle` melalui linker C++. Lihat [konfigurasi contoh](../../examples/CMakeLists.txt).

Gunakan [API C++](../../include/rook/vm.hpp) untuk memuat program dan mengatur binding per instance. Host dapat menyediakan implementasi `rook::Platform` lewat `rook::Options::platformFactory`. Setiap VM memiliki platform sendiri yang dibuat ketika program pertama kali memakai fungsi platform.
