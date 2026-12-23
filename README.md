# sbpipe — Mini project Lập trình điều khiển thiết bị

Linux character driver phát triển từ `Lab5/simplebuf_indep/simplebuf.c`. Module tạo hai thiết bị `/dev/sbpipe0` và `/dev/sbpipe1`, mỗi thiết bị có ring buffer, mutex và hai wait queue riêng.

## 1. Nền tảng kiểm thử

- Ubuntu 26.04.1 LTS, x86-64, máy ảo QEMU/KVM, 4 vCPU, RAM 2 GiB.
- Kernel: `7.0.0-48-generic`; GCC 15.2.0 (`x86_64-linux-gnu-gcc`); pahole v1.31.
- Chỉ nạp và kiểm thử module trong máy ảo. Không chạy phiên bản lỗi trên máy thật.

## 2. Cấu trúc mã nguồn

```text
simplebuf.c                           # Driver Lab 5 gốc
sbpipe.c                              # Driver chính
Makefile                              # Kbuild
run_tests.sh                          # Script kiểm thử tổng
tests/test_sbpipe.c                    # Test C/pthreads
experiments/buggy/sbpipe.c             # Driver cố ý ngủ khi giữ mutex
experiments/buggy/sleep_with_lock.patch # Khác biệt so với driver đúng
experiments/buggy/logs/                # Log thí nghiệm lỗi
logs/                                 # Log biên dịch và kiểm thử
```

## 3. Biên dịch và nạp module

Trong Ubuntu VM, cài công cụ và headers đúng kernel đang chạy:

```bash
sudo apt update
sudo apt install -y build-essential git pahole linux-headers-$(uname -r)
uname -r
nproc
make clean
make W=1 CC=x86_64-linux-gnu-gcc
sudo insmod ./sbpipe.ko
ls -l /dev/sbpipe0 /dev/sbpipe1
cat /sys/module/sbpipe/parameters/capacity
```

Capacity mặc định 4096 byte, tối thiểu 64 byte. Để thử capacity khác, gỡ module sau khi đóng hết file rồi nạp với `sudo insmod ./sbpipe.ko capacity=128`.

Ví dụ đọc/ghi đơn giản (trên VM):

```bash
printf 'HELLO SBPIPE' | sudo tee /dev/sbpipe0 >/dev/null
sudo timeout 5 cat /dev/sbpipe0
sudo rmmod sbpipe
```

Thông báo bỏ qua BTF khi không có `vmlinux` không ngăn việc tạo module. Lần biên dịch chính thức không có warning/error.

## 4. Thiết kế

Ring buffer có `head` (vị trí ghi), `tail` (vị trí đọc), `count` (số byte hiện có) và `capacity`. Bất biến: `0 <= count <= capacity`, `head, tail < capacity`, `head == (tail + count) % capacity`.

Mutex riêng của mỗi thiết bị bảo vệ dữ liệu, vùng staging `scratch`, các chỉ số và số writer đang mở. Reader và writer nhả mutex trước khi chờ, lấy lại mutex và kiểm tra điều kiện trong vòng lặp sau khi thức. `READ_ONCE`/`WRITE_ONCE` được dùng cho các biến trạng thái được quan sát trong điều kiện chờ ngoài mutex. Dữ liệu chỉ được commit vào ring buffer hoặc tiêu thụ sau khi sao chép user thành công. Write tối đa 64 byte cần đủ chỗ cho toàn bộ yêu cầu; write lớn hơn có thể trả về một phần. EOF khi buffer rỗng và không còn writer mở. Thiết bị không hỗ trợ seek.

## 5. Chạy toàn bộ bộ test

```bash
sudo ./run_tests.sh
echo "Exit code: $?"
```

Script chạy trên VM có từ 2 CPU trở lên, biên dịch lại driver và test, quản lý nạp/gỡ module, chạy các test có timeout, thu thập kernel log. Exit code 0 khi mọi kiểm tra đạt; khác 0 nếu có lỗi. Log được lưu trong `logs/run-*/`.

Các nhóm test: load/default capacity, FIFO, wrap-around, partial write, blocking read/write, EOF wake, atomic write, nonblock, signal read/write, EFAULT read/write, poll, seek, independent devices, stress, unload while open, unload cleanup, custom capacity và kernel log.

Stress test dùng 4 writer + 4 reader; mỗi record 64 byte gồm magic, writer ID, sequence và payload xác định. Bitmap phát hiện sequence trùng/thiếu, payload được so sánh với dữ liệu tái tạo. Writer giữ mở bổ sung tránh EOF sớm. Sau ít nhất 60 giây, dừng writer và đọc hết dữ liệu còn lại.

## 6. Thí nghiệm driver lỗi

Tạo bản sao ngoài thư mục driver chính, giữ nguyên bộ test:

```bash
bugdir=$(mktemp -d "$HOME/sbpipe-buggy.XXXXXX")
mkdir -p "$bugdir/tests"
cp experiments/buggy/sbpipe.c "$bugdir/sbpipe.c"
cp Makefile run_tests.sh "$bugdir/"
cp tests/test_sbpipe.c "$bugdir/tests/"
(cd "$bugdir"; sudo ./run_tests.sh)
echo "Buggy exit code: $?"
```

Phiên bản lỗi giữ mutex trong lúc reader chờ dữ liệu, ngăn writer/release thay đổi điều kiện chờ. Timeout 1000 ms giới hạn thời gian bế tắc của thí nghiệm. Dự kiến bộ test báo FAIL, không phải kết quả hợp lệ của driver chính.

## 7. Kết quả thực nghiệm

| Phiên bản | PASS (không tính kernel log) | FAIL | Kernel log | Exit code |
|---|---:|---:|---|---:|
| Driver đúng lần đầu | 20 | 0 | PASS | 0 |
| Driver lỗi | 17 | 3 | PASS | 1 |
| Driver đúng lần cuối | 20 | 0 | PASS | 0 |

Ba test thất bại trên driver lỗi: `blocking_read`, `eof_wake`, `stress` (errno 110/ETIMEDOUT được ghi nhận ở stress).

Lần chạy cuối: 4 writer + 4 reader, 60.09 giây, 54,238,589 record, 3,471,269,696 byte. Số record gửi và nhận khớp cho từng writer; bộ test không phát hiện mất, trùng hoặc hỏng dữ liệu trong lần chạy này.

- Log chính thức: `logs/run-20261222T162914Z-4224/`.
- Log driver lỗi: `experiments/buggy/logs/run-20261222T162227Z-3819/`.

Giữ nguyên các log gốc, bao gồm `test.log` và `dmesg-full.log`. Kết quả thực nghiệm không phải chứng minh hình thức cho mọi lịch thực thi có thể xảy ra.
