# sbpipe — ARM64 Linux Character Device Driver (FIFO Pipe)

Character device driver `sbpipe` hiện thực ống dẫn FIFO dạng ring buffer trên nhân **Linux 5.15.163 ARM64** (kiểm thử trong QEMU), cung cấp 2 thiết bị độc lập `/dev/sbpipe0` và `/dev/sbpipe1` với đồng bộ hóa đa luồng (`mutex`, `wait_queue`), `poll()`, `O_NONBLOCK`, xử lý EOF/tín hiệu, và bảo đảm ghi nguyên tử với gói `<= 64 byte`.

## Cấu trúc thư mục

```text
sbpipe-project/
├── driver/
│   ├── sbpipe.c                 # Mã nguồn kernel module sbpipe
│   └── Makefile                 # Cross-compile ARM64 và deploy sang QEMU
├── tests/
│   ├── test_sbpipe.c            # 11 test case chức năng và trường hợp biên
│   ├── stress_sbpipe.c          # Stress test 4 Writers + 4 Readers (mặc định 60s)
│   ├── run_tests.sh             # Script tự động nạp/gỡ module, test và soi dmesg
│   └── Makefile                 # Cross-compile bộ test bằng aarch64-linux-gnu-gcc
├── logs/
│   ├── sbpipe_test_60s.log      # Log nghiệm thu chính thức trên nhánh master
│   ├── fi_nolock_func.log       # Fault Injection A: test chức năng khi bỏ mutex
│   ├── fi_nolock_stress.log     # Fault Injection A: stress test 10s khi bỏ mutex
│   ├── fi_nolock_dmesg.log      # Fault Injection A: dmesg khi bỏ mutex
│   └── fi_spinlock_dmesg.log    # Fault Injection B: dmesg khi giữ spinlock qua copy_to_user
├── .gitignore
└── README.md
```

## Nhánh Git và các mốc chính

* `master`: Mã nguồn sạch đã đồng bộ tên `sbpipe`, bộ kiểm thử tự động, toàn bộ log và tài liệu:
  * `1da7ae1` — Implement `sbpipe` character driver with mutex, wait queues, and poll.
  * `f4605b8` — Sync driver naming to `sbpipe`, add tests and clean 60s verification log.
* `fault-injection`: Nhánh tách riêng lưu 2 kịch bản cố ý gây lỗi để đối chứng:
  * `8b5eb17` — Fault injection A: vô hiệu hóa khóa `mutex` để kích hoạt data race.
  * `d50ac38` — Fault injection B: giữ `spinlock` khi gọi `copy_to_user()` để kích hoạt `CONFIG_DEBUG_ATOMIC_SLEEP` và `lockdep`.

Xem khác biệt của từng kịch bản lỗi so với bản sạch `f4605b8`:

```bash
git diff f4605b8..8b5eb17 -- driver/sbpipe.c
git diff f4605b8..d50ac38 -- driver/sbpipe.c
```

## Môi trường kiểm thử

* Host Linux: `aarch64-linux-gnu-gcc` và cây build nhân Linux `5.15.163` ARM64.
* QEMU ARM64: `5.15.163 aarch64`, 4 vCPU (`linux,dummy-virt`), bật debug khóa (`lockdep` và `CONFIG_DEBUG_ATOMIC_SLEEP`), SSH qua `student@localhost` cổng `2222`.

## Biên dịch và chạy kiểm thử

### 1. Cross-compile và đẩy sang QEMU (trên máy host)

```bash
cd ~/sbpipe-project/driver && make deploy
cd ~/sbpipe-project/tests && make deploy
```

*(Các chương trình test được biên dịch với `-O2 -Wall -Wextra -Werror -pthread`.)*

### 2. Chạy chu trình kiểm thử tự động (trên QEMU)

```bash
chmod +x ~/run_tests.sh
# Chạy kiểm tra nhanh 5 giây
~/run_tests.sh 5

# Chạy nghiệm thu chính thức 60 giây và lưu log
~/run_tests.sh 60 | tee ~/sbpipe_test_60s.log
```

Script `run_tests.sh` thực hiện tuần tự:
1. Xóa `dmesg` cũ và nạp `sbpipe.ko` với `capacity=4096`.
2. Chạy 11 bài test chức năng và biên (`test_sbpipe`): FIFO wrap-around, `lseek()` trả `-ESPIPE`, EOF khi hết writer, blocking read/write wakeup, `O_NONBLOCK` trả `-EAGAIN`, ngắt tín hiệu `-ERESTARTSYS` → `EINTR`, con trỏ lỗi `-EFAULT` không mất dữ liệu, `poll()` (`POLLIN`/`POLLOUT`/`POLLHUP`), cách ly `/dev/sbpipe0` và `/dev/sbpipe1`, ghi nguyên tử `<= 64 byte`.
3. Kiểm tra `rmmod` bị từ chối khi `/dev/sbpipe0` còn mở và gỡ sạch sau khi đóng hết file descriptor.
4. Nạp lại module và chạy `stress_sbpipe` (4 Writers + 4 Readers) với gói 64 byte (`magic`, `writer_id`, `seq`, payload xác định, checksum FNV-1a 32-bit); đối chiếu số gói, tổng `seq` và XOR `seq` theo từng writer.
5. Gỡ module và rà soát `dmesg` (không có `BUG:`/`WARNING:`/`Oops:`/`Call Trace:`/`lockdep`).

### 3. Dọn file biên dịch

```bash
make -C ~/sbpipe-project/driver clean
make -C ~/sbpipe-project/tests clean
```

## Tóm tắt kết quả kiểm chứng

### Bản driver sạch (`master` — `logs/sbpipe_test_60s.log`)

* **Functional & edge-case tests:** `11 PASSED, 0 FAILED`.
* **Kiểm tra an toàn `rmmod`:** Chặn gỡ khi còn fd mở; gỡ thành công sau khi đóng hết fd.
* **Stress test 60s (4 Writers + 4 Readers, gói 64 byte):**

| Writer | TX (packets) | RX (packets) | `sum_ok` | `xor_ok` |
| :--- | ---: | ---: | :---: | :---: |
| Writer 0 | 817,589 | 817,589 | YES | YES |
| Writer 1 | 820,162 | 820,162 | YES | YES |
| Writer 2 | 815,444 | 815,444 | YES | YES |
| Writer 3 | 815,285 | 815,285 | YES | YES |
| **Tổng** | **3,268,480** | **3,268,480** | **YES** | **YES** |

* **Dung lượng & thông lượng:** `199.49 MB` trong `60.08s` (`3.32 MB/s`), `errors=0`.
* **Kernel `dmesg`:** Sạch (`0 BUG/WARNING/lockdep`), chỉ có thông điệp nạp/gỡ đồng bộ `sbpipe: loaded` và `sbpipe: unloaded`.

### Đối chứng Fault Injection (`fault-injection`)

* **Kịch bản A — Vô hiệu hóa `mutex` (`8b5eb17`, `logs/fi_nolock_*.log`):**
  * `test_sbpipe`: `10 PASSED, 1 FAILED` — lỗi ở bài #11 (`Atomic <=64B concurrent writes`, sai số gói mỗi writer; `errno=11` trên dòng báo lỗi là giá trị sót lại từ các bài `O_NONBLOCK` trước đó).
  * `stress_sbpipe` (10s): `errors=166`, `40.33 MB` trong `10.11s` (`3.99 MB/s`), phát hiện lỗi hỏng/xen kẽ gói (`ret=-3`, sai checksum FNV-1a) và lệch số gói ở cả 4 writer:

| Writer | TX (packets) | RX (packets) | Chênh lệch (RX − TX) | `sum_ok` | `xor_ok` |
| :--- | ---: | ---: | ---: | :---: | :---: |
| Writer 0 | 166,020 | 122,435 | −43,585 | NO | NO |
| Writer 1 | 163,706 | 119,983 | −43,723 | NO | NO |
| Writer 2 | 164,405 | 188,978 | +24,573 | NO | NO |
| Writer 3 | 166,453 | 229,371 | +62,918 | NO | NO |
| **Tổng** | **660,584** | **660,767** | **+183** | **NO** | **NO** |

  * `dmesg`: Không xuất hiện `Oops`/`WARNING`/`lockdep` — chứng minh chỉ kiểm tra `dmesg` là chưa đủ để phát hiện data race mà cần stress test kiểm tra toàn vẹn dữ liệu.
* **Kịch bản B — Giữ `spinlock` qua `copy_to_user()` (`d50ac38`, `logs/fi_spinlock_dmesg.log`, chạy sau reboot QEMU):**
  * `CONFIG_DEBUG_ATOMIC_SLEEP`: Báo `BUG: sleeping function called from invalid context at include/linux/uaccess.h:174` (`in_atomic(): 1`, `irqs_disabled(): 0`, `pid: 671`, `cat`) với call trace qua `__might_fault` → `sbpipe_read+0x1fc/0x34c [sbpipe]`.
  * `lockdep`: Báo `[ BUG: Invalid wait context ]` phát hiện cố giữ khóa ngủ `&mm->mmap_lock` (`{3:3}`) trong khi đang giữ `#0 (&dev->lock){+.+.}-{3:3}` và `#1 (fi_slock){+.+.}-{2:2}`.
