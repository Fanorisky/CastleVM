# CastleVM dan API host

## Dari source sampai executable

1. Lexer membentuk token dengan lokasi file, baris, dan kolom. Parser recursive descent membangun AST dan menerapkan prioritas operator.
2. Compiler memuat seluruh modul yang dijangkau, mengumpulkan signature, lalu menyusun layout field dan tabel method virtual. Override mempertahankan indeks method induknya.
3. Compiler memeriksa tipe saat menurunkan ekspresi ke instruksi register. Setiap register memiliki tipe statis. Konversi integer ke float menggunakan instruksi tersendiri.
4. Verifier memeriksa signature, tipe operand, register tujuan, indeks tabel, target cabang, dan inisialisasi register pada semua jalur yang dapat dicapai.
5. CastleVM menjalankan instruksi tersebut secara langsung. Backend C menghasilkan fungsi C per fungsi Rook, operasi aritmetika, label, percabangan, dan pemanggilan melalui tabel method. Executable native tidak memuat interpreter bytecode.

Direktori [src/compiler](../src/compiler), [src/vm](../src/vm), dan [src/runtime](../src/runtime) memisahkan frontend, VM, dan runtime bersama. [builtins.inc](../include/rook/builtins.inc) menjadi sumber urutan ID serta signature builtin.

## Format RBC v3

Header delapan byte adalah `52 42 43 00 03 00 00 00`. Angka multibyte menggunakan little-endian. Setelah header ada indeks entry, tabel nama file, string literal, kelas, fungsi, dan deklarasi eksternal. Tabel menyimpan panjang unsigned 32-bit sebelum isinya. String memakai panjang byte dan data tanpa terminator. Nama file source di metadata dapat berupa path absolut dari lingkungan build.

Setiap fungsi membawa nama, hasil, jumlah parameter, lokasi, register bertipe, serta instruksi. Parameter menempati register awal. Method menerima `this` di r0. Instruksi berisi opcode 8-bit, lokasi tiga integer 32-bit, operand a/b/c 32-bit, immediate 64-bit, dan daftar register argumen. Immediate menyimpan angka literal, bit double, indeks tabel, atau target lompatan absolut. Daftar opcode ada di [program.hpp](../include/rook/program.hpp) dan urutan serialisasi di [bytecode.cpp](../src/vm/bytecode.cpp). Gunakan `rook disasm berkas.rbc` untuk melihat versi file dan instruksinya. Perintah `castlevm --version` menampilkan versi runtime serta versi RBC tertinggi yang didukungnya. Menyimpan ulang bytecode dengan `rook build lama.rbc -o baru.rbc` memakai format terbaru tanpa mengompilasi ulang logika program.

RBC v3 menambahkan instruksi `Extend` untuk mempertahankan identitas objek saat menjalankan constructor turunan. Register b memuat objek induk, immediate menunjuk kelas turunan, dan argumen berisi nilai awal field baru. Setelah memeriksa kelas objek, runtime menambahkan field dan memperbarui kelas pada objek yang sama. Register a menerima referensi tersebut dengan tipe turunan.

Loader tetap menerima RBC v2 yang mendukung interface dan tabel kontrak, serta RBC v1 tanpa metadata kontrak. RBC menggunakan urutan ID builtin yang sama antara compiler dan runtime. Gunakan versi yang sama untuk membangun dan menjalankan file. Loader membatasi ukuran tabel serta anggaran alokasi decoding. Verifikasi bukan jaminan isolasi. Gunakan source, bytecode, dan binding dari sumber tepercaya.

## Objek dan memori

Nilai runtime menggunakan `CvValue` dengan tag untuk Void, Int, Float, Bool, String, array atau objek. Semua register di frame aktif menjadi root GC. Collector mark-and-sweep menelusuri isi array dan field kelas dengan worklist, sehingga dapat membersihkan siklus. Nilai sementara dapat bertahan sampai register ditimpa atau fungsi selesai. Koleksi sinkron dipicu oleh jumlah objek heap atau pemanggilan `collect()`. Ukuran buffer gambar dan klip audio tidak termasuk `heapSize()`. Cache platform dilepas saat runtime berakhir.

Closure disimpan sebagai objek yang mengimplementasikan interface sesuai signature. Variabel yang dapat diubah bersama memakai sel di heap. Coroutine menyimpan posisi eksekusi dan variabel lokal dalam objek frame bertipe. Ketika ada coroutine yang sedang berhenti pada `yield`, hot reload menolak perubahan instruksi pada method `resume` miliknya. Perubahan layout capture juga memerlukan restart.

Kedalaman stack dibatasi 256 frame dan total 4.194.304 slot. Error runtime menyertakan stack trace untuk kedua target. Backend native memerlukan dukungan unwinding C agar exception dari runtime dapat diteruskan ke entry point.

## Embedding dari C

[Contoh host](../examples/embedding/main.c) mendaftarkan fungsi `award`, menjalankan [level.rook](../examples/embedding/level.rook) sebagai bytecode, lalu mencetak `Host score: 100`. Dari root repo setelah build, jalankan perintah berikut.

```sh
cmake --install build --prefix "$PWD/build/sdk"
cmake -S examples/embedding -B build/host -G Ninja -DCMAKE_PREFIX_PATH="$PWD/build/sdk"
cmake --build build/host
build/sdk/bin/rook build examples/embedding/level.rook -o build/level.rbc
build/host/host build/level.rbc
```

Header publik [embed.h](../include/rook/embed.h) menyediakan `cv_run_file` dan `cv_run_bytes`. Setiap pemanggilan membuat VM baru dan mengembalikan nol bila eksekusi berhasil. Nilai dari `main` diterima melalui parameter `result`. Buffer `error` diisi bila ada kegagalan. Inisialisasikan `CvHost` dengan nol, lalu isi tabel `CvBinding`, jumlah binding, opsi frame atau instruksi, dan lokasi aset sesuai kebutuhan. VM memerlukan linker C++ walaupun kode host ditulis dalam C11.

Callback mengikuti tipe `CvNative` pada [castle.h](../include/rook/castle.h). Periksa jumlah argumen dan tag sebelum membaca union. Kembalikan tipe sesuai deklarasi `extern fn`. Gunakan `cv_string(ctx, data)` untuk membuat string Rook dan `cv_chars(value)` untuk meminjam isi string saat callback berlangsung. Hindari menyimpan pointer ke heap Rook setelah callback selesai. Untuk referensi objek, host bertanggung jawab atas tipe kelas serta elemen array yang benar. Runtime hanya mengecek tag hasil callback. Jangan membuat pointer objek atau memanggil helper internal dengan indeks buatan.

## Embedding dari C++20

Paket CMake mengekspor `Rook::castle`, `Rook::castle_runtime`, dan `Rook::rook_compiler`. Hubungkan `Rook::rook_compiler` untuk kompilasi source dari host.

```cpp
#include <rook/vm.hpp>

int main() {
    rook::CompileOptions options;
    options.roots = {"lib"};
    auto program = rook::compile("examples/hello.rook", options);
    rook::VM vm(std::move(program));
    return vm.run();
}
```

API `rook::compile` menerima path source dan opsi resolusi modul. Parsing manifest merupakan tanggung jawab CLI. Untuk bytecode, buka stream biner lalu panggil `rook::load`. Gunakan `vm.bind(name, callback, user)` sebelum eksekusi bila ada fungsi eksternal. Tangkap `std::exception` untuk melaporkan error.

## Binding native saat AOT

Untuk deklarasi `extern fn twice(n: Int) -> Int`, sediakan simbol C `rook_twice` dalam file objek.

```c
#include <rook/castle.h>
CvValue rook_twice(CvContext* ctx, const CvValue* args, int n, void* user) {
    (void)ctx;
    (void)user;
    if (n != 1 || args[0].tag != CV_INT) return cv_void();
    return cv_add(args[0], args[0]);
}
```

```sh
cc -std=c11 -I include -c twice.c -o twice.o
rook build main.rook --native --link twice.o -o app
```

Ulangi `--link` untuk menambah objek lain. Binding statis AOT menerima `user` bernilai NULL. Pada VM gunakan API embedding untuk mendaftarkan callback. CLI tidak memuat library native secara dinamis.
