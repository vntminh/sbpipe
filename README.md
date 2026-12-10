# sbpipe

Character device FIFO phát triển từ mã bài 5.3. Module đăng ký major động và tạo hai thiết bị `/dev/sbpipe0` và `/dev/sbpipe1`. Mỗi thiết bị có ring buffer, mutex và hai wait queue riêng.

## Nền tảng đã dùng

Ubuntu 24.04.5 LTS x86-64 trong QEMU, Linux `7.0.0-44-generic`, 2 vCPU. Driver cần headers khớp với kernel đang chạy. Trong môi trường này, kernel được build bằng `x86_64-linux-gnu-gcc-13` và pahole 1.25.

```bash
sudo apt install build-essential gcc-13 pahole patch python3
uname -r
nproc
pahole --version
ls -l "/lib/modules/$(uname -r)/build/Makefile"
```

## Build và chạy

```bash
make CC=x86_64-linux-gnu-gcc-13
sudo insmod ./sbpipe.ko
ls -l /dev/sbpipe0 /dev/sbpipe1
cat /sys/module/sbpipe/parameters/capacity
sudo rmmod sbpipe
```

Tham số `capacity` mặc định là 4096 byte cho mỗi device. Module từ chối giá trị dưới 64 byte để một yêu cầu ghi 64 byte luôn có thể được phục vụ nếu đủ chỗ. Thiết bị là stream và `lseek()` trả `ESPIPE`.

Driver chỉ cập nhật chỉ số vòng và số byte đang dùng dưới mutex. Mỗi lần ghi tối đa 64 byte chờ đủ chỗ cho cả lần ghi. Các lần ghi lớn hơn có thể trả số byte nhỏ hơn yêu cầu. Khi biết cần chờ, reader hoặc writer nhả mutex trước khi ngủ và kiểm tra lại trạng thái sau khi thức dậy. Reader nhận EOF trên buffer rỗng sau khi file cuối cùng có quyền ghi đóng. Nếu copy với user space thất bại, dữ liệu và trạng thái FIFO được giữ nguyên.

## Chạy toàn bộ bộ test

Chạy trên VM, bằng tài khoản có `sudo`. Script nạp lại module với capacity mặc định, thực hiện kiểm thử vòng đời và tự khôi phục module gốc sau khi chạy phiên bản cố ý lỗi.

```bash
set -o pipefail
bash run_all.sh 2>&1 | tee run_all.log
```

Script trả 0 khi mọi phép thử đạt. Build có cảnh báo hoặc kernel có cảnh báo/lỗi mới làm script trả mã khác 0. Nếu tên compiler khác nhưng tương ứng đúng với compiler dùng để build kernel, đặt biến môi trường `KBUILD_CC` trước khi chạy. Log thô của kernel và kết quả từng nhóm test nằm ở thư mục `logs/run-*` mà script in ra. `run_all.log` ghi toàn bộ đầu ra của lần chạy.

| Mã | Điều kiện và thao tác | Kết quả đạt |
| --- | --- | --- |
| T01 | Nạp module, ghi HELLO và WORLD vào hai minor, đọc lần lượt | Hai device tồn tại, kết quả FIFO lần lượt là HEL, LO và WORLD |
| T02 | FIFO rỗng, giữ một writer, cho reader chờ rồi gửi PING | Reader thức và đọc PING |
| T03 | FIFO rỗng và reader chờ, sau đó đóng writer cuối | Reader nhận EOF |
| T04 | Lấp đầy buffer và khởi động writer, sau đó giải phóng 1 byte | Writer tiếp tục và dữ liệu ghi được đọc đúng |
| T05 | Writer chờ ghi 64 byte trên buffer đầy, giải phóng 10 rồi thêm 54 byte | Writer còn chờ sau 10 byte và ghi đủ 64 byte khi có chỗ |
| T06 | Mở O_NONBLOCK và thử FIFO rỗng, còn 10 byte, đầy và hết writer | EAGAIN khi cần chờ, ghi dài được ghi một phần, EOF khi hết writer và hết dữ liệu |
| T07 | Dịch chỉ số đến gần cuối ring và ghi qua điểm vòng | Đọc đủ 64 byte theo đúng thứ tự |
| T08 | Gọi lseek và poll ở các trạng thái khác nhau | ESPIPE, tập sự kiện đọc và ghi khớp trạng thái |
| T09 | Sao chép 64 byte qua biên trang không truy cập được | Đọc và ghi trả EFAULT, FIFO giữ nguyên |
| T10 | Phát SIGALRM cho read đang chờ trên buffer rỗng và write đang chờ trên buffer đầy | User space nhận EINTR, dữ liệu đang có được giữ nguyên |
| T11 | Chạy 4 writer và 4 reader trong 65 giây, mỗi lần 64 byte | Mọi luồng hoạt động, mọi ID xuất hiện đúng một lần và payload đúng |
| T12 | Gọi rmmod khi thiết bị mở, rồi đóng descriptor và gọi lại | Lần đầu bị từ chối, lần sau gỡ sạch thiết bị và sysfs |
| T13 | Đợi reader vào read rồi cho writer ghi. Lặp lại trên biến thể giữ mutex khi ngủ | Driver gốc nhận PING, driver lỗi trả ETIMEDOUT, test ghi nhận mã 3 |
| T14 | Đối chiếu toàn bộ dmesg trước và sau chạy | Không có cảnh báo hoặc lỗi kernel mới |

## Tài liệu

- Đề bài Lập trình điều khiển thiết bị và mã simplebuf.c của bài 5.3.
- [Linux Kernel Driver Basics](https://docs.kernel.org/driver-api/basics.html).
- [Linux Kernel Locking Guide](https://docs.kernel.org/kernel-hacking/locking.html).
- [Building External Modules](https://docs.kernel.org/kbuild/modules.html).
- [signal(7)](https://man7.org/linux/man-pages/man7/signal.7.html).
