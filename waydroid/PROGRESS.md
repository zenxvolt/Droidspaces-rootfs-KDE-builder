# Progres Waydroid untuk Droidspaces

Diperbarui 2 Januari 2027. Panduan pengguna:
[Bahasa Indonesia](../docs/id/waydroid.md), [Inggris](../docs/en/waydroid.md).

## Hasil di ponsel

| Bagian | Poco F5 (marble, Adreno 725, 5.10) | Poco X5 (moonstone, Adreno 619, 5.4) |
| --- | --- | --- |
| Boot dan tampilan | Dipakai | 30 detik, 1080×2400 |
| Penggambaran GPU | Jalan | Jalan, 52–54 FPS saat scroll pada layar 60 Hz |
| Salinan oleh GPU | Belum dicek ulang | Semua frame, 0 oleh CPU |
| Internet aplikasi | Jalan lewat `ds-app-proxy` | Jalan langsung dengan UID 12000+ |
| Suara | Jalan, dikonfirmasi pengguna | Jalan, diukur |
| Mikrofon | Jalan, dikonfirmasi pengguna | Diuji dengan nada buatan |
| Getar | Force-feedback, dikonfirmasi pengguna | LED-class, diukur |
| Pengaman root KernelSU | Terpasang | Diuji (BakaSU 35259) |
| `GAPPS` | Belum dipasang | Boot, internet, Play Store terbuka; belum login |

## Penyebab yang ditemukan

- **Salinan GPU tidak pernah aktif.** libEGL Android tidak mengumumkan
  `EGL_EXT_image_dma_buf_import`, sehingga helper selalu menyerah. Pemeriksaan
  itu dilewati pada EGL Android; impor pertama yang menentukan.
- **KernelSU kehilangan manajer dan izin root.** `ksu_handle_rename()` hanya
  mencocokkan akhiran `/system/packages.list` dan UID 1000, tanpa memeriksa
  apakah prosesnya di dalam container. Rootfs menyimpan direktori itu sebagai
  `/data/ds-system`. Patch kernelnya ada di repositori `stone-kernel-ci`, branch
  `bakasu/ignore-container-packages-list`, dan belum pernah dibangun.
- **Internet aplikasi.** Poco X5 menolak soket UID yang di ponsel tercatat tanpa
  INTERNET. Poco F5 membuang paket UID yang tidak dikenalnya. Yang pertama
  diatasi dengan UID 12000+, yang kedua dengan proxy.
- **Suara berhenti setelah sesaat.** HAL menulis lebih dari yang diminta, dan
  server melupakan kelebihannya. Kedua sisi lalu saling menunggu.
- **Suara kresek.** HAL hanya menyangga 21 ms dan Anland tidak menyangga apa pun.
  Bridge kini menyimpan 80 ms dan mendahului speaker 60 ms.
- **Mikrofon terlalu pelan.** Ucapan di Poco F5 hanya 3–10 % dari skala penuh.
- **Stop berakhir dengan SIGKILL.** Droidspaces meminta mati lewat
  `/run/initctl`, yang tidak ada. `ds-initctl.sh` kini menjawabnya.

## Yang belum selesai

- **Senter dan kamera.** Keduanya butuh camera provider di Android. Anland sudah
  punya layanan kamera (I420, mode rekam video), tanpa kontrol senter. Di Poco F5
  LED senter ada di `/sys/class/leds/led:torch_*`; di Poco X5 tidak ditemukan.
- **Suara setelah bridge restart.** Anland baru bersuara lagi setelah dibuka ulang.
- **Sensor, Vulkan, `arm64_32`**, dan ponsel non-Snapdragon belum diuji.
- **Zygone** sebagai pengganti Anland: protokol Wayland-nya tampak cocok, belum
  dicoba. Zygone tidak punya jalur mikrofon.
- `ds-app-proxy` belum diuji terhadap pembatasan internet per aplikasi di dalam
  Android, dan belum diperiksa orang lain.

## Menguji dan mencari masalah

- Workflow [Build Waydroid RootFS](../.github/workflows/build-waydroid-rootfs.yml)
  membangun helper, menjalankan `tests/run-bridge-test.sh`, lalu mengemas image.
- `tests/run-init-test.sh` tidak dijalankan di CI dan belum dijalankan ulang sejak
  pengaman root dan getar ditambahkan ke `ds-waydroid-init`.
- Log di dalam rootfs: `ds-waydroid-boot.log`, `ds-waydroid-bridge.log`,
  `ds-app-proxy.log`, `data/ds-waydroid-logcat.txt`. `ds-waydroid-diag`
  mengumpulkan jaringan dan suara; `ds-waydroid-benchmark` mengukur FPS.
- Mode touchpad Anland membuat `adb shell input swipe` hanya menggerakkan kursor.
  Kirim sentuhan dari dalam container.
