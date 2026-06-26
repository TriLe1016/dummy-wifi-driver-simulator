# Trình Giả Lập Card Mạng Wi-Fi Ảo (`dummywifi`) - Linux Kernel Module

Dự án phát triển một Linux Kernel Module (Trình điều khiển thiết bị) đóng vai trò là một card mạng Wi-Fi ảo. Driver tương tác trực tiếp với subsystem Wi-Fi chuẩn của Linux (`cfg80211`) và Network Stack để giả lập đầy đủ các hành vi của một thiết bị Wi-Fi thực tế bao gồm: đăng ký card mạng động, quét mạng bất đồng bộ (Scan AP), tự động phản hồi gói tin ICMP (Ping loopback), và cho phép điều khiển cấu hình từ không gian người dùng (userspace) thông qua DebugFS.

Dự án này là minh chứng trực quan cho các khái niệm nâng cao trong lập trình Linux Kernel: điều khiển đồng thời (mutex, spinlock), tích hợp Netlink/mac80211, thao tác trực tiếp trên Socket Buffer (`sk_buff`), tuân thủ quy tắc khóa của hệ điều hành (`rtnl_lock`, `wiphy_lock`), và làm việc với hệ thống file ảo DebugFS. Rất phù hợp để đưa vào CV ứng tuyển các vị trí Lập trình hệ thống / Hệ điều hành / Lập trình nhúng (Embedded Linux).

---

## Các Tính Năng Nổi Bật

1. **Tích hợp `cfg80211` chuẩn chỉnh**: Đăng ký một thiết bị không dây ảo (`wiphy`) hiển thị đầy đủ trên các công cụ quản lý mạng của Linux (`iw`, `rfkill`, v.v.).
2. **Quản lý Vòng đời Card mạng Động**: Hỗ trợ thêm/xóa giao diện ảo (ví dụ: `dummywifi0`) đảm bảo đồng bộ hóa an toàn với các khóa hệ thống (`RTNL lock` và `Wiphy mutex lock`).
3. **Giả lập Quét mạng Wi-Fi Bất đồng bộ (Asynchronous Scan)**: Tiếp nhận yêu cầu quét mạng từ lệnh `iw scan`, giả lập quét và trả về danh sách các Access Point (AP) ảo với các thông số tùy chỉnh về SSID, tốc độ truyền, khả năng bảo mật và độ mạnh tín hiệu (RSSI) thông qua Kernel Workqueue.
4. **Vòng lặp Phản hồi Gói tin ICMP (Ping Loopback)**: Tự động bắt gói tin ICMP Echo Request (Ping) đi ra, tráo địa chỉ MAC/IP nguồn và đích, tính toán lại checksum IP/ICMP, và đẩy ngược lại vào Network Stack thông qua `netif_rx` với tỉ lệ mất gói 0% (bỏ qua ARP phân giải nhờ cờ `IFF_NOARP`).
5. **Giao tiếp DebugFS thời gian thực**: Tạo file ảo tại `/sys/kernel/debug/dummywifi/sim_rssi` cho phép người dùng thay đổi trực tiếp độ mạnh tín hiệu sóng Wi-Fi giả lập ngay khi driver đang chạy.

---

## Yêu Cầu Hệ Thống

- **Hệ điều hành Linux** (Đã kiểm thử trên Kernel 6.x / Ubuntu 24.04 LTS)
- **Kernel Headers** tương thích với phiên bản kernel hiện tại:
  ```bash
  sudo apt update
  sudo apt install build-essential linux-headers-$(uname -r) git iw -y
  ```

---

## Hướng Dẫn Biên Dịch & Cài Đặt

### 1. Biên dịch Module
Biên dịch driver bằng file `Makefile` đi kèm:
```bash
make
```
Sau khi biên dịch thành công, file kernel object `dummywifi.ko` sẽ được tạo ra.

### 2. Nạp Module vào Kernel
Nạp driver ảo vào nhân hệ điều hành:
```bash
# Nạp module phụ thuộc cfg80211 trước
sudo modprobe cfg80211

# Nạp module dummywifi của chúng ta
sudo insmod dummywifi.ko
```
Kiểm tra log của kernel để xác nhận driver đã nhận diện thành công:
```bash
sudo dmesg | tail -n 20
```

---

## Xác Thực & Kiểm Thử

### 1. Kiểm tra Card mạng ảo
Xác minh giao diện mạng `dummywifi0` đã tự động được tạo và đăng ký:
```bash
# Kiểm tra bằng lệnh ip link
ip link show dummywifi0

# Kiểm tra bằng công cụ không dây iw
iw dev
```

### 2. Kích hoạt và Test Ping Loopback
Bật card mạng ảo lên và gán địa chỉ IP thử nghiệm:
```bash
# Kích hoạt interface
sudo ip link set dummywifi0 up

# Gán địa chỉ IP cho card
sudo ip addr add 192.168.99.1/24 dev dummywifi0

# Test Ping (Driver được lập trình để tự động phản hồi lại IP 192.168.99.100)
ping -c 4 -I dummywifi0 192.168.99.100
```
*Kết quả mong đợi (0% loss, phản hồi siêu tốc):*
```
64 bytes from 192.168.99.100: icmp_seq=1 ttl=64 time=0.028 ms
...
4 packets transmitted, 4 received, 0% packet loss, time 3108ms
```

### 3. Kiểm tra Quét AP Wi-Fi
Yêu cầu quét mạng Wi-Fi ảo bằng lệnh `iw`:
```bash
sudo iw dev dummywifi0 scan
```
*Kết quả mong đợi (Quét thấy 2 AP giả lập bất đồng bộ):*
```
BSS 00:11:22:33:44:01(on dummywifi0)
        TSF: 0 usec (0d, 00:00:00)
        freq: 2412.0
        beacon interval: 100 TUs
        capability: ESS Privacy ShortSlotTime (0x0411)
        signal: -50.00 dBm
        SSID: TriLe_AP_20224170
        Supported rates: 1.0* 2.0* 5.5* 11.0* 
BSS 00:11:22:33:44:02(on dummywifi0)
        TSF: 0 usec (0d, 00:00:00)
        freq: 2437.0
        beacon interval: 100 TUs
        capability: ESS Privacy ShortSlotTime (0x0411)
        signal: -70.00 dBm
        SSID: Free_Wifi_Guest
        Supported rates: 1.0* 2.0* 5.5* 11.0* 
```

### 4. Thay đổi độ mạnh tín hiệu (DebugFS)
Đọc giá trị RSSI mặc định của AP 1 (tính bằng mBm, ví dụ 5000 mBm = -50 dBm):
```bash
sudo cat /sys/kernel/debug/dummywifi/sim_rssi
```
Thay đổi độ mạnh tín hiệu thành `-30 dBm` (tương ứng nhập `3000` mBm):
```bash
echo "3000" | sudo tee /sys/kernel/debug/dummywifi/sim_rssi
```
Thực hiện quét lại Wi-Fi và bạn sẽ thấy tín hiệu của AP 1 thay đổi ngay lập tức:
```bash
sudo iw dev dummywifi0 scan | grep signal
```

---

## Gỡ Bỏ Module & Dọn Dẹp

Khi muốn dừng hoạt động và gỡ bỏ driver ra khỏi hệ thống:
```bash
# Hạ interface xuống
sudo ip link set dummywifi0 down

# Gỡ bỏ module ra khỏi Kernel
sudo rmmod dummywifi

# Dọn dẹp các file rác sinh ra khi biên dịch
make clean
```

---

## Cấu Trúc Mã Nguồn

* **`dummywifi.c`**: File mã nguồn chính chứa toàn bộ logic driver:
  * Đăng ký platform device ảo.
  * Cấu hình và đăng ký wiphy (bands, channels, rates, limits).
  * Xử lý vòng đời interface an toàn nhờ khóa RTNL/wiphy locks.
  * Xử lý gói tin mạng trong `dummywifi_xmit` sử dụng cấu trúc `sk_buff`.
  * Mô phỏng quét mạng bất đồng bộ qua Workqueue cùng cơ chế giải phóng tham chiếu `cfg80211_put_bss` chống rò rỉ bộ nhớ.
  * Tích hợp hệ thống file DebugFS cho userspace.
* **`Makefile`**: Tập lệnh biên dịch module.
* **`.gitignore`**: Chặn các file nhị phân và file tạm của Kernel tự động tạo ra khi chạy `make`.

---

## Bản Quyền

Dự án này được phát hành dưới giấy phép mã nguồn mở GPL-v2.
