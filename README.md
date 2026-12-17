# `sbpipe` — Concurrent Pipe-like Linux Character Device Driver

Bài tập lớn cuối học phần **Lập trình điều khiển thiết bị** (Trường Đại học Công nghệ — ĐHQGHN).

Driver `sbpipe` phát triển từ `simplebuf.c` (Lab 5), cung cấp hai thiết bị ký tự tuần tự (stream) hoạt động độc lập như pipe: `/dev/sbpipe0` và `/dev/sbpipe1`, an toàn với nhiều tiến trình đọc/ghi đồng thời.

---

## Cấu trúc thư mục

```text
.
├── Makefile          # Biên dịch module sbpipe.ko (hỗ trợ BUG_NO_LOCK=1 để kiểm chứng lỗi)
├── simplebuf.c       # Mã nguồn gốc từ Lab 5 (tham chiếu lịch sử phát triển)
├── sbpipe.c          # Mã nguồn driver sbpipe hoàn chỉnh
├── run_tests.sh      # Script duy nhất chạy toàn bộ 16 test case (TC01–TC16) & kiểm tra dmesg
├── tests/
│   ├── Makefile      # Biên dịch chương trình kiểm thử C/pthreads
│   └── test_sbpipe.c # Bộ kiểm thử chức năng, trường hợp biên và stress test 4W/4R
└── README.md         # Hướng dẫn biên dịch, nạp module và chạy kiểm thử
```

---

## Nền tảng kiểm thử

- **Môi trường**: QEMU (`ARM64 virt`, tăng tốc phần cứng HVF trên Apple Silicon) chạy Ubuntu 24.04.5 LTS (`aarch64`).
- **Kernel**: `6.8.0-155-generic` (cũng tương thích biên dịch 0 cảnh báo trên Linux 6.12–7.0 x86-64).
- **Số CPU**: 4 vCPU (`-smp 4`), RAM 2048 MB.

### Cài đặt công cụ cần thiết trên Ubuntu / QEMU guest

```bash
sudo apt-get update
sudo apt-get install -y build-essential linux-headers-$(uname -r) gcc make
```

---

## Hướng dẫn biên dịch & nạp module

### 1. Biên dịch driver và chương trình kiểm thử

```bash
make all
make -C tests all
```

### 2. Nạp và gỡ module thủ công

Nạp với dung lượng mặc định (`capacity=4096` byte cho mỗi thiết bị):

```bash
sudo insmod ./sbpipe.ko
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
```

Hoặc nạp với dung lượng tùy chỉnh (ví dụ `256` byte):

```bash
sudo insmod ./sbpipe.ko capacity=256
```

Kiểm tra thiết bị và log kernel:

```bash
ls -l /dev/sbpipe0 /dev/sbpipe1
cat /sys/class/sbpipe/sbpipe0/dev /sys/class/sbpipe/sbpipe1/dev
dmesg | tail -n 20
```

Gỡ module (chỉ thành công khi không còn tiến trình nào mở thiết bị):

```bash
sudo rmmod sbpipe
```

Dọn dẹp tệp biên dịch:

```bash
make clean
```

---

## Hướng dẫn chạy toàn bộ bộ kiểm thử

Chạy toàn bộ 16 test case (`TC01`–`TC16`), bao gồm stress test **4 luồng ghi + 4 luồng đọc trong 62 giây** và giám sát `dmesg`:

```bash
sudo ./run_tests.sh
```

Script trả về mã thoát **`0`** khi và chỉ khi toàn bộ 16 test case đạt và `dmesg` không xuất hiện bất kỳ `oops`, `BUG`, `WARNING`, `Call Trace` hay cảnh báo debug kernel nào.

Tùy chỉnh thời lượng stress test (mặc định `62` giây):

```bash
sudo STRESS_SECONDS=62 ./run_tests.sh
```

---

## Kiểm chứng khả năng phát hiện lỗi thật (`BUG_NO_LOCK=1`)

Để chứng minh bộ test phát hiện được lỗi đồng thời thật khi bỏ khóa bảo vệ vùng găng trong `sbpipe_read()` và `sbpipe_write()`:

```bash
make clean
make BUG_NO_LOCK=1 all
sudo SKIP_BUILD=1 STRESS_SECONDS=5 ./run_tests.sh
```

Trên phiên bản không có lock này, các bài test đồng thời (`TC09` và `TC15`) sẽ thất bại do race condition gây trộn lẫn, mất hoặc đọc trùng gói tin.

Sau khi kiểm chứng, biên dịch lại bản chuẩn:

```bash
make clean && make all
```
