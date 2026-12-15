# sbpipe — Pipe-like Linux Character Device Driver

Bài tập lớn cuối học phần **Lập trình điều khiển thiết bị** (Học kỳ I, năm học 2026–2027, Trường Đại học Công nghệ – ĐHQGHN).

## Cấu trúc thư mục

- `driver/sbpipe.c`: Mã nguồn driver hoàn chỉnh (2 thiết bị `/dev/sbpipe0`, `/dev/sbpipe1`, ring buffer động `capacity`, bảo vệ bằng `mutex`, wait queue `read_wq`/`write_wq`, `stream_open`, ghi nguyên tử `<= 64` byte, `O_NONBLOCK`, xử lý tín hiệu `-ERESTARTSYS`, `-EFAULT` bảo toàn buffer và `poll()`).
- `driver/sbpipe_buggy.c`: Phiên bản cố ý bỏ khóa `dev->lock` trong `sbpipe_read()`/`sbpipe_write()` dùng để chứng minh bộ test phát hiện được lỗi đồng thời thật.
- `driver/Makefile`: Makefile biên dịch `sbpipe.ko` và `sbpipe_buggy.ko`.
- `tests/test_suite.c`: Bộ kiểm thử chức năng (`TC02–TC13`).
- `tests/test_stress.c`: Stress test đa luồng (`TC15`, 4 luồng ghi + 4 luồng đọc chạy 60 giây với khung 64 byte kiểm chứng CRC32 + bitset số thứ tự).
- `scripts/run_tests.sh`: Script tự động chạy toàn bộ `TC01–TC16`, theo dõi `dmesg` và trả về mã thoát `0` khi tất cả đều đạt.
- `logs/`: Lưu nguyên bản `final_test_run.log`, `final_dmesg_run.log` và `buggy_run.log`.

## Môi trường kiểm thử

- Nền tảng: QEMU x86-64 (`-m 1024 -smp 2`), Ubuntu 24.04 LTS
- Kernel: `5.15.163-edu` (2 CPU)

## Hướng dẫn biên dịch

1. **Biên dịch kernel module (0 cảnh báo):**
   ```bash
   make -C driver clean
   make -C driver KDIR=/root/linux-5.15.163
   ```
   *(Nếu biên dịch trực tiếp trên máy ảo Ubuntu có sẵn kernel headers, dùng `KDIR=/lib/modules/$(uname -r)/build`.)*

2. **Biên dịch các chương trình kiểm thử:**
   ```bash
   gcc -Wall -Wextra -Werror -O2 -pthread -o tests/test_suite tests/test_suite.c
   gcc -Wall -Wextra -Werror -O2 -pthread -o tests/test_stress tests/test_stress.c
   ```

## Hướng dẫn chạy kiểm thử

Đưa 4 tệp `driver/sbpipe.ko`, `tests/test_suite`, `tests/test_stress`, `scripts/run_tests.sh` vào cùng một thư mục trên máy ảo/QEMU (chạy tối thiểu 2 CPU), sau đó chạy:

```bash
chmod +x run_tests.sh
sudo -v
./run_tests.sh
echo "EXIT_CODE=$?"
```

- Script trả về `EXIT_CODE=0` khi toàn bộ `TC01–TC16` đều đạt và `dmesg` không có `Oops`, `BUG` hay `WARNING`.
- Kết quả chi tiết được lưu vào `test_run.log` và `dmesg_run.log`.

## Tái hiện lỗi đồng thời trên `sbpipe_buggy.ko`

```bash
sudo insmod sbpipe_buggy.ko capacity=64
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
./test_suite
sudo rmmod sbpipe_buggy

sudo insmod sbpipe_buggy.ko capacity=4096
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
./test_stress 10
sudo rmmod sbpipe_buggy
```
