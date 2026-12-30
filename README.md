# PhoneCamPro — 1080p@120fps & 4K@30fps Windows 11 Sistem Kamerası

Telefonunuzu (Android) **USB** veya **Yerel Ağ (Wi-Fi)** üzerinden bilgisayarınıza yüksek kare hızında (**1080p @ 120 FPS**) veya yüksek çözünürlükte (**4K @ 30 FPS**) düşük gecikmeli kamera olarak bağlamanızı sağlayan tam yerel sistem.

## Neden "Virtual Cam" Gibi Gözükmez?
OBS Virtual Camera gibi klasik DirectShow filtreleri yerine **Windows 11 yerleşik Media Foundation Camera Source (`MFCreateVirtualCamera`)** mimarisi kullanılır:
- **Adında "Virtual" geçmez**: Uygulama içinden cihaz adını dilediğiniz gibi ayarlayabilirsiniz (varsayılan: `HD Pro USB Camera`).
- **Tam sistem uyumluluğu**: Windows Ayarlar > Kameralar, Windows Kamera uygulaması, Chrome/Edge, Discord, Zoom, Teams ve OBS'te doğrudan sistem kamerası olarak görünür.
- **Test Signing / Sürücü İmzası Gerekmez**: Windows'u güvensiz Test Moduna almadan normal kullanıcı olarak çalışır.

---

## Mimari Özeti
| Bileşen | Teknoloji | Görev |
|---|---|---|
| `build\PhoneCamSource.dll` | C++20, COM, Media Foundation (`IMFMediaSourceEx`, `IMFMediaStream2`) | Windows 11 FrameServer içinde çalışır; yüksek hassasiyetli timer ile **120 FPS / 4K30 NV12** akış sunar, çözünürlük farklıysa otomatik ölçekler |
| `build\PhoneCamPro.exe` | C++20, Win32, Direct3D11, DXVA GPU H.264/HEVC Decoder | Telefondan USB/Wi-Fi akışını alır, GPU ile düşük gecikmeli NV12'ye çözer, kilit gerektirmeyen paylaşılan bellek (`C:\ProgramData\PhoneCamPro\framebuf.shm`) ile kameraya aktarır |
| `android\` | Kotlin, Camera2 (`ConstrainedHighSpeedCaptureSession`), `MediaCodec` Surface | Sensörden doğrudan sıfır kopya donanım H.264/HEVC kodlama ile **1080p@120fps** ve **4K@30fps** yayınlar |

---

## Hızlı Kurulum (Windows 11)

1. **Derleme (zaten derlenmiş olarak `build\` klasöründe hazır):**
   - Yeniden derlemek için `windows\build_windows.bat` dosyasını çalıştırın.
2. **Sistem Kamerasını Kaydetme (Tek Seferlik — Yönetici):**
   - `scripts\register_camera.bat` dosyasına sağ tıklayıp **Yönetici olarak çalıştır** deyin (veya `PhoneCamPro.exe` içindeki **"Sürücüyü Kaydet (Yönetici)"** butonuna basın).
   - Bu işlem `PhoneCamSource.dll` dosyasını `%ProgramFiles%\PhoneCamPro\` altına kopyalar, Windows FrameServer (`LocalService` + `AppContainer`) erişim izinlerini ayarlar ve COM kaydını tamamlar.
3. **Uygulamayı Başlatma:**
   - `build\PhoneCamPro.exe` dosyasını açın.
   - İstediğiniz cihaz adını yazın (örn. `HD Pro USB Camera`) ve **Kamerayı Başlat** butonuna tıklayın.
   - Telefonu kurmadan önce hemen test etmek için **"Test Sinyali Başlat"** butonuna basıp Windows Kamera / Discord / Chrome'da kamerayı seçerek canlı görüntüyü doğrulayabilirsiniz.

---

## Android Uygulamasını Kurma ve Bağlama

1. `android\` klasörünü **Android Studio** ile açıp telefonunuza yükleyin (veya Android SDK kuruluysa `scripts\build_android.bat` çalıştırın).
2. Telefonda **PhoneCamPro** uygulamasını açın ve kamera iznini verin.
3. **Bağlantı Seçenekleri:**
   - **USB (En Düşük Gecikme — 1080p@120fps & 4K@30fps için önerilen):**
     - Telefonda *Geliştirici Seçenekleri > USB Hata Ayıklama* açık olsun ve USB kablosuyla PC'ye bağlayın.
     - `adb.exe` sistem PATH'inde veya `build\tools\adb.exe` içinde bulunduğunda, PC uygulamasında **"USB ile Bağlan (ADB)"** butonuna tıklamanız yeterlidir (`adb forward tcp:55555 tcp:55555` otomatik yapılır).
     - *ADB olmadan USB alternatifi:* Telefonun **USB İnternet Paylaşımı (USB Tethering)** özelliğini açıp telefondaki IP adresini PC'de manuel IP kutusuna girerek bağlanabilirsiniz.
   - **Yerel Ağ (Wi-Fi — 5 GHz / Wi-Fi 6 önerilir):**
     - Telefon ve PC aynı Wi-Fi ağındayken telefon otomatik olarak **"Yerel Ağda Bulunan Telefonlar"** listesinde görünür. Seçip **"Wi-Fi / IP Bağlan"** butonuna tıklayın.

---

## Desteklenen Kamera Modları
- `1920x1080 @ 120 FPS` (Camera2 `ConstrainedHighSpeedCaptureSession` + Yüksek Çözünürlüklü Windows FrameServer Timer)
- `3840x2160 (4K) @ 30 FPS`
- `1920x1080 @ 60 FPS`
- `1920x1080 @ 30 FPS`
- `1280x720 @ 60 FPS` / `30 FPS`

> **Not:** PC'deki bir uygulama (ör. Discord) kamerayı 720p30 açarken telefonunuz 4K30 veya 1080p120 gönderse bile, `PhoneCamSource.dll` görüntüyü gerçek zamanlı olarak hedef çözünürlüğe ölçekler.

## Kaldırma
Sisteme kaydedilen kamera bileşenini tamamen kaldırmak için `scripts\unregister_camera.bat` dosyasını yönetici olarak çalıştırmanız yeterlidir.
