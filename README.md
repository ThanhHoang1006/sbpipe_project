# sbpipe — ARM64 Linux Character Device Driver (FIFO Pipe)

Character device driver `sbpipe` cài đặt đường ống FIFO dạng ring buffer trên nhân **Linux 5.15.163 ARM64** (kiểm thử trong QEMU), cung cấp 2 thiết bị độc lập `/dev/sbpipe0` và `/dev/sbpipe1` với đồng bộ hóa đa luồng (`mutex`, `wait_queue`), `poll()`, `O_NONBLOCK`, xử lý EOF/tín hiệu, và bảo đảm ghi nguyên tử với gói `<= 64 byte`.

## Cấu trúc thư mục

```text
sbpipe-project/
├── driver/
│   ├── sbpipe.c                 # Mã nguồn kernel module sbpipe
│   └── Makefile                 # Cross-compile ARM64 và deploy sang QEMU
├── tests/
│   ├── test_sbpipe.c            # 11 test case chức năng, trường hợp biên và --check-cap
│   ├── stress_sbpipe.c          # Stress test 4 Writers + 4 Readers (mặc định 60s)
│   ├── run_tests.sh             # Script tự động kiểm tra capacity, nạp/gỡ module, test và soi dmesg
│   └── Makefile                 # Cross-compile bộ test bằng aarch64-linux-gnu-gcc
├── logs/
│   ├── sbpipe_test_60s.log      # Log nghiệm thu chính thức cuối cùng trên nhánh master
│   ├── fi_nolock_func.log       # Fault Injection A: test chức năng khi bỏ mutex
│   ├── fi_nolock_stress.log     # Fault Injection A: stress test 10s khi bỏ mutex
│   ├── fi_nolock_dmesg.log      # Fault Injection A: dmesg khi bỏ mutex
│   ├── fi_spinlock_run.log      # Fault Injection B: run_tests.sh 2 bắt lỗi tại STEP 6
│   └── fi_spinlock_dmesg.log    # Fault Injection B: dmesg khi giữ spinlock qua copy_to_user
├── report/
│   ├── sbpipe_report.tex        # Mã nguồn LaTeX báo cáo bài tập lớn
│   ├── sbpipe_report.pdf        # Bản PDF báo cáo hoàn chỉnh (10 trang chính + phụ lục)
│   └── uet_logo.png             # Logo Trường ĐH Công nghệ - ĐHQGHN
├── .gitignore
└── README.md
```

## Nhánh Git và các mốc chính

* `master`: Mã nguồn sạch đã đồng bộ tên `sbpipe`, bộ kiểm thử tự động mở rộng, toàn bộ log và tài liệu:
  * `1da7ae1` — Implement `sbpipe` character driver with mutex, wait queues, and poll.
  * `f4605b8` — Sync driver naming to `sbpipe`, add tests and clean 60s verification log.
  * `7935a61` — Add README and fault-injection verification logs.
  * `fa5e3c9` — Harden driver atomics/cleanup (`READ_ONCE`/`WRITE_ONCE`, `stream_open`, `mutex_destroy`) and expand test suite coverage.
  * `9b561c3` — Handle broken-driver shutdown deadlocks in tests and sync README/logs.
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

*(Có thể override `KDIR`, `ARCH`, `CROSS`, `CC` từ dòng lệnh `make`. Các chương trình test được biên dịch với `-O2 -Wall -Wextra -Werror -pthread`.)*

### 2. Chạy chu trình kiểm thử tự động (trên QEMU)

```bash
chmod +x ~/run_tests.sh
# Chạy kiểm tra nhanh 5 giây
~/run_tests.sh 5

# Chạy nghiệm thu chính thức 60 giây và lưu log
~/run_tests.sh 60 2>&1 | tee ~/sbpipe_test_60s.log
```

Script `run_tests.sh` thực hiện tuần tự:
1. Xóa `dmesg` cũ và kiểm tra tham số module `capacity`: từ chối `capacity=32` (`< 64`), kiểm chứng `capacity=256` trên cả 2 thiết bị (`test_sbpipe --check-cap 256`) và gỡ sạch, sau đó nạp mặc định không truyền tham số (`capacity=4096`).
2. Chạy 11 bài test chức năng và biên (`test_sbpipe`, hỗ trợ mọi `capacity >= 64`): FIFO đọc từng phần & wrap-around, `lseek()` trả `-ESPIPE`, EOF khi hết writer, blocking read/EOF wakeup, blocking write (`<= 64B` atomic và `> 64B` ngủ khi đầy / lưu tối đa chỗ trống và trả về ngay khi có chỗ), `O_NONBLOCK` (`-EAGAIN` và partial write `> 64B`), ngắt tín hiệu `-ERESTARTSYS` → `EINTR` (cả `read`, `write 64B`, `write > 64B`), con trỏ lỗi `-EFAULT` không làm đổi buffer (cả `0x10` và vùng `mmap` 2 trang vắt qua `PROT_NONE`), `poll()` non-blocking (gồm biên trống `32B < 64B`) & blocking wakeup (`POLLIN`/`POLLOUT`/`POLLHUP`), cô lập `/dev/sbpipe0` và `/dev/sbpipe1`, ghi nguyên tử `<= 64 byte`.
3. Kiểm tra `rmmod` bị từ chối khi `/dev/sbpipe0` còn mở và xác nhận sau khi đóng hết file descriptor không còn sót module, `/dev/sbpipe*`, `/sys/class/sbpipe_class` hay `/proc/devices`.
4. Nạp lại module và chạy `stress_sbpipe` (4 Writers + 4 Readers) với gói 64 byte (`magic`, `writer_id`, `seq`, payload xác định, checksum FNV-1a 32-bit) ở 2 cấu hình: `STEP 4a` chạy `60s` trên `capacity=4096` mặc định và `STEP 4b` chạy `15s` trên `capacity=1000` lẻ (`1000 % 64 = 40`, ép gói nguyên tử 64B vắt qua cuối vòng và chạm ngưỡng trống `< 64B`); đối chiếu `TX == RX`, `sum_seq`, `xor_seq` và kiểm soát treo (`pthread_timedjoin_np`).
5. Gỡ module sạch và rà soát `dmesg` (không có `BUG:`/`WARNING:`/`Oops:`/`Call Trace:`/`lockdep`).

### 3. Dọn file biên dịch

```bash
make -C ~/sbpipe-project/driver clean
make -C ~/sbpipe-project/tests clean
```

## Tóm tắt kết quả kiểm chứng

### Bản driver sạch (`master` — `logs/sbpipe_test_60s.log`)

* **Kiểm tra tham số `capacity`:** Từ chối `capacity=32` (`-EINVAL`); `capacity=256` đạt trên cả 2 thiết bị; nạp mặc định đạt `4096` byte.
* **Functional & edge-case tests:** `11 PASSED, 0 FAILED`.
* **Kiểm tra an toàn `rmmod`:** Chặn gỡ khi còn fd mở; gỡ sạch không để lại `/dev/sbpipe*`, `/sys/class/sbpipe_class` hay `/proc/devices`.
* **Stress test 4 Writers + 4 Readers (gói 64 byte — `STEP 4a` 60s `cap=4096` & `STEP 4b` 15s `cap=1000`):**

| Writer | TX (`cap=4096`) | RX (`cap=4096`) | TX (`cap=1000`) | RX (`cap=1000`) | `sum_ok` | `xor_ok` |
| :--- | ---: | ---: | ---: | ---: | :---: | :---: |
| Writer 0 | 586,743 | 586,743 | 108,882 | 108,882 | YES | YES |
| Writer 1 | 574,772 | 574,772 | 109,080 | 109,080 | YES | YES |
| Writer 2 | 585,397 | 585,397 | 107,616 | 107,616 | YES | YES |
| Writer 3 | 551,921 | 551,921 | 109,451 | 109,451 | YES | YES |
| **Tổng** | **2,298,833** | **2,298,833** | **435,029** | **435,029** | **YES** | **YES** |

* **Dung lượng & thông lượng:** `140.31 MB` trong `60.07s` (`2.34 MB/s`) ở `capacity=4096` và `26.55 MB` trong `15.03s` (`1.77 MB/s`) ở `capacity=1000`, `errors=0`.
* **Kernel `dmesg`:** Sạch (`0 BUG/WARNING/lockdep`), chỉ có thông báo từ chối `capacity=32` dự kiến và các cặp thông điệp nạp/gỡ `sbpipe: loaded` / `sbpipe: unloaded`.

### Đối chứng Fault Injection (`fault-injection`)

* **Kịch bản A — Vô hiệu hóa `mutex` (`logs/fi_nolock_*.log`):**
  * `test_sbpipe`: `10 PASSED, 1 FAILED` — lỗi ngay ở bài #11 (`Atomic <=64B concurrent writes`, báo `[FAIL] valid writer tag (line 920)` do hỏng/xen kẽ byte trong khung 64B).
  * `stress_sbpipe` (10s): `errors=265` (gồm `261` gói hỏng/xen kẽ `ret=-1` / `ret=-3` sai magic & checksum FNV-1a, cộng `4` luồng reader bị treo khi kết thúc `err=110` / `ETIMEDOUT`), `63.43 MB` trong `13.02s` (`4.87 MB/s`), và lệch số gói nghiêm trọng ở cả 4 writer:

| Writer | TX (packets) | RX (packets) | Chênh lệch (RX − TX) | `sum_ok` | `xor_ok` |
| :--- | ---: | ---: | ---: | :---: | :---: |
| Writer 0 | 162,410 | 253,999 | +91,589 | NO | NO |
| Writer 1 | 163,152 | 418,662 | +255,510 | NO | NO |
| Writer 2 | 156,192 | 177,840 | +21,648 | NO | NO |
| Writer 3 | 162,729 | 188,700 | +25,971 | NO | NO |
| **Tổng** | **644,483** | **1,039,201** | **+394,718** | **NO** | **NO** |

  * `dmesg`: Không xuất hiện `Oops`/`WARNING`/`lockdep` — chứng minh chỉ kiểm tra `dmesg` là chưa đủ để phát hiện data race mà cần stress test kiểm tra toàn vẹn dữ liệu và kiểm soát deadlock.
* **Kịch bản B — Giữ `spinlock` qua `copy_to_user()` (`logs/fi_spinlock_run.log`, `logs/fi_spinlock_dmesg.log`):**
  * Chạy trực tiếp `~/run_tests.sh 2`: các bài kiểm thử ở user-space đi qua, nhưng `STEP 6` bắt chính xác lỗi kernel debug từ `Comm: test_sbpipe` và trả mã thoát `1` (`SOME TESTS FAILED`).
  * `CONFIG_DEBUG_ATOMIC_SLEEP` & `lockdep`: Báo `BUG: sleeping function called from invalid context` và `[ BUG: Invalid wait context ]`; dùng `scripts/faddr2line` trên `sbpipe.ko` ánh xạ `sbpipe_read+0x1f8/0x3f0` trực tiếp về lời gọi `copy_to_user()` tại `driver/sbpipe.c:136`.
