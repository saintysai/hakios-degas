# Batas bukti perangkat

## Input

Acuan statis berasal dari berkas OS306 dalam folder flash B27. SHA-256 manifest lama adalah `b45f07e10fd16fbc5dacadff052fa0d11077d21b6ee13fa829c496a04e416cc9`. Hanya boot, init_boot, vendor_boot, dtbo dan lk dibaca. Lihat [hasil inventaris](../reports/os306-static.json). Informasi ini belum menunjukkan slot aktif atau versi sistem yang sedang berjalan.

Pembacaan mengikuti [header boot Android](https://source.android.com/docs/core/architecture/bootloader/boot-image-header), [vendor boot](https://source.android.com/docs/core/architecture/partitions/vendor-boot-partitions) dan [tabel DT](https://source.android.com/docs/core/architecture/dto/partitions). Header Android v4 dengan kernel 16.626.503 byte memiliki empat byte pembuka 02 21 4c 18. Ini identifikasi format dari magic saja. Ramdisk generik berukuran 3.070.423 byte. Vendor boot v4 memuat dua fragmen ramdisk dan satu entri DTB dalam tabel v0. DTB memiliki 1.693 node. DTBO memiliki 642 node. Keduanya dibaca terpisah tanpa menerapkan overlay.

## Profil host

- [board.toml](../devices/degas/board.toml) berisi identitas saja dengan daftar fitur kosong. [Profil awal](../soc/mt6897.toml) sengaja tidak memasukkan tebakan parameter di luar data DTB. Validator upstream akan menandai tiga bidang yang tidak ada bila profil awal dipakai langsung.
- [Profil untuk uji skema](../reports/schema-01/mt6897.toml) mengisi uart0 dari /__symbols__/uart0 yang menunjuk /soc/serial@11001000. Ada empat UART di DTB. Simbol ini belum membuktikan adanya konsol debug yang bisa diakses.
- io_base dan io_size mengikuti pembulatan 16 MiB sesuai [tools/devicetree.py](https://github.com/oosexgang/xnu-kernel-mtk-helio/blob/fa0e15fe6a991a0ec28157a934103c65b8f86038/tools/devicetree.py#L170-L179) untuk subset blok di profil. Hasilnya hanya untuk validasi struktur. Rentang I/O itu belum diverifikasi untuk akses perangkat keras atau pemetaan kernel. Jangan menganggapnya RAM bebas.
- DT mencatat GICv3, PSCI SMC, timer ARM 13 MHz, empat A510 dan empat A715. Pengelompokan awal berdasarkan model CPU memberi indeks A715 4–7. [Aturan kapasitas upstream](https://github.com/oosexgang/xnu-kernel-mtk-helio/blob/fa0e15fe6a991a0ec28157a934103c65b8f86038/tools/devicetree.py#L109-L131) mengambil inti berkapasitas maksimum sehingga 4–6 terpilih. Indeks 7 bernilai 1024 sementara 4–6 bernilai 1080. Tidak ada perubahan frekuensi atau urutan aktivasi CPU.
- DTBO memuat dua simbol panel dan referensi touch SPI. Panel yang terpasang, framebuffer LK, lokasi ramoops dan memori yang tersedia saat boot belum dipastikan. Tidak ditemukan compatible ramoops atau simple-framebuffer di DTB statis yang diperiksa. Data tambahan dari LK dapat berbeda saat runtime.

## Urutan kerja selanjutnya

Pertama, siapkan pengujian parser dan rekonstruksi format Android v4 secara offline dengan data sintetis. Verifikasi penanganan LZ4, init_boot, vendor_boot dan tabel DT sebelum menyentuh integrasi loader. Pisahkan kode platform XNU dari asumsi Helio tentang eMMC dan blok display. Kumpulkan bukti runtime minimal secara baca-saja jika akses tersedia. Jangan mengirim dump mentah ke server. Jangan menebak area RAM, lokasi log atau framebuffer. Tidak ada instruksi flash untuk fase ini.
