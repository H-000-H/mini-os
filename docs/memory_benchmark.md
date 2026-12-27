# mini-os Memory Allocator Benchmark Report

> Pure-English report covering the current `mini-os` memory subsystem ([`src/memory.c`](../src/memory.c), [`inc/memory.h`](../inc/memory.h), [`inc/mem_heap.h`](../inc/mem_heap.h)).

---

## 1. Evaluated Architecture

- **Freelist Core (`DEFAULT`)**: O(1) 23-bin segregated free lists (`bin_bitmap` + `free_bins[23]`) with `8`-byte allocated headers on 32-bit targets, 4-byte boundary-tag neighbor coalescing, dual-magic double-free protection (`0xA5A5A5A5` / `0x5A5A5A5A`), and high-end power-of-2 aligned allocation (`mini_os_memory_alloc_aligned()` / `mini_os_malloc_aligned()`, descending `ALIGN_DOWN` split to keep low free memory contiguous).
- **Dynamic 16 B-Quantum Bitmap Zone (`CONFIG_OPEN_SLAB=1`)**: Replaces fixed size-class dynamic slabs. Borrows `1 KiB` (`64 x 16 B` quantum) pages on demand from the high end of freelist blocks (`1..MINI_OS_OPEN_BM_MAX_BYTES`, default `128 B`), tracks allocations in two 64-bit bitmaps (`busy_bm` and `end_bm`) with SWAR O(log k) run finding, 4 tightest-fit availability buckets (`bm_avail[4]`), a 64-bit bloom filter for O(1) non-bitmap `free()` routing, interior/double-free/header pointer rejection, and immediate empty-page coalescing back to the freelist.
- **Static Slab Options**:
  - **Built-in `.bss` slab (`CONFIG_MINI_OS_SLAB_STATIC=1`)**: Completely compiled out (`0 B` `.bss`) when off. When enabled, provisions `s_mini_os_slab_static_mem[MINI_OS_SLAB_STATIC_SIZE]` (`CONFIG_MINI_OS_SLAB_STATIC_SIZE`, defaulting to `MINI_OS_SLAB_CLASS_COUNT * MINI_OS_SLAB_PAGE_SIZE = 5120 B`, or `6144 B` with `CONFIG_MINI_OS_SLAB_512`) and integrates automatically with `mini_os_malloc()` / `mini_os_free()`.
  - **Standalone `mini_os_slab_t` API**: Allows callers to initialize independent multi-class (`slot_size == 0`) or uniform fixed-slot (`slot_size > 0`) static slabs over caller-owned buffers regardless of `CONFIG_MINI_OS_SLAB_STATIC`.

---

## 2. 32-bit MCU-Layout (`-m32`, 4 B Pointers, 64 KiB Heap)

Measured with `gcc -std=c99 -O2 -m32` on a `65,536 B` (`64 KiB`) heap matching 32-bit Cortex-M pointer and header sizes (`hdr = 8 B`, `MIN_BLOCK = 16 B`).

| Workload (64 KiB Heap) | Mode | Live Payload (`Util %`) | Freelist `free_space` | Max Contiguous Block | Freelist Frag % | Latency (`ns/op`) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: |
| `W1_mix_16_512_oom` (3x churn 16..512 B + OOM fill) | `DEFAULT` | `58,457 B (89.2%)` | `3,880 B` | `328 B` | `91.5%` | `55.6` |
| `W1_mix_16_512_oom` (3x churn 16..512 B + OOM fill) | `OPEN_BM` | `58,531 B (89.3%)` | `3,352 B` | `392 B` | `88.3%` | `56.3` |
| `W2_cyclic_24_256` (3000-step 24/48/96/256 B churn) | `DEFAULT` | `32,880 B (50.2%)` | `29,952 B` | `27,411 B` | `8.5%` | `15.8` |
| `W2_cyclic_24_256` (3000-step 24/48/96/256 B churn) | `OPEN_BM` | `32,880 B (50.2%)` | `29,640 B` | `26,211 B` | `11.6%` | `27.4` |
| `W3_pure_16B_oom` (pure 16 B allocations to OOM) | `DEFAULT` | `43,680 B (66.7%)` | `0 B` | `0 B` | `0.0%` | `7.7` |
| `W3_pure_16B_oom` (pure 16 B allocations to OOM) | `OPEN_BM` | **`62,560 B (95.5%)`** | `0 B` | `0 B` | `0.0%` | `12.5` |
| `W4_pure_64B_oom` (pure 64 B allocations to OOM) | `DEFAULT` | `58,240 B (88.9%)` | `0 B` | `0 B` | `0.0%` | `8.1` |
| `W4_pure_64B_oom` (pure 64 B allocations to OOM) | `OPEN_BM` | **`62,592 B (95.5%)`** | `0 B` | `0 B` | `0.0%` | `14.6` |
| `W5_mix128_dma1K` (mixed 16..128 B + 1 KiB aligned DMA) | `DEFAULT` | `46,438 B (70.9%)` | `11,072 B` | `1,136 B` | `89.7%` | `16.7` |
| `W5_mix128_dma1K` (mixed 16..128 B + 1 KiB aligned DMA) | `OPEN_BM` | `45,883 B (70.0%)` | `6,560 B` | `1,352 B` | `79.4%` | `38.4` |
| `W6_mix_16_128_churn` (450-slot steady churn + 4 KiB DMA) | `DEFAULT` | `14,689 B` | `47,952 B` | `41,400 B` | `13.7%` (`4K_DMA=OK`) | `—` |
| `W6_mix_16_128_churn` (450-slot steady churn + 4 KiB DMA) | `OPEN_BM` | `14,689 B` | `37,664 B` | `37,656 B` | **`0.0%`** (`4K_DMA=OK`) | `—` |

- With `CONFIG_OPEN_SLAB=1` and `CONFIG_MINI_OS_SLAB_STATIC=1` enabled together (`BOTH`, `-m32`), `mini_os_memory_t` pools achieve `58,531 B (89.3%)` on `W1`, `32,880 B (50.2%)` on `W2`, `62,560 B (95.5%)` on `W3`, `62,592 B (95.5%)` on `W4`, and `45,811 B (69.9%)` on `W5`.
- Note on `W6` `freelist free_space`: under `OPEN_BM`, partially populated `1 KiB` bitmap pages retain freed `16 B` quantums in `bm_avail[4]` for immediate same-page reuse and return the full `1 KiB` block to the freelist once `busy_bm == 0`, keeping the main freelist completely unfragmented (`0.0%` fragmentation).

---

## 3. 64-bit Host with ASan + UBSan (`ptr=8 B`, 64 KiB Heap)

Measured with `gcc -std=c99 -O2 -fsanitize=address,undefined -fno-sanitize-recover=all -Werror` on `65,536 B`:

| Workload (64-bit ASan+UBSan) | Mode | Live Payload (`Util %`) | Freelist `free_space` | Max Block | Frag % |
| :--- | :--- | ---: | ---: | ---: | ---: |
| `W1_mix_16_512_oom` | `DEFAULT` / `OPEN_BM` | `58,916 B (89.9%)` / `58,103 B (88.7%)` | `3,144 B` / `3,688 B` | `328 B` / `424 B` | `89.6%` / `88.5%` |
| `W2_cyclic_24_256` | `DEFAULT` / `OPEN_BM` | `32,880 B (50.2%)` / `32,880 B (50.2%)` | `29,808 B` / `29,416 B` | `27,155 B` / `25,971 B` | `8.9%` / `11.7%` |
| `W3_pure_16B_oom` | `DEFAULT` / `OPEN_BM` | `32,768 B (50.0%)` / `61,568 B (93.9%)` | `0 B` / `0 B` | `0 B` / `0 B` | `0.0%` / `0.0%` |
| `W4_pure_64B_oom` | `DEFAULT` / `OPEN_BM` | `58,240 B (88.9%)` / `61,632 B (94.0%)` | `0 B` / `40 B` | `0 B` / `32 B` | `0.0%` / `20.0%` |
| `W5_mix128_dma1K` | `DEFAULT` / `OPEN_BM` | `46,438 B (70.9%)` / `45,384 B (69.3%)` | `10,880 B` / `6,568 B` | `1,104 B` / `1,280 B` | `89.9%` / `80.4%` |

---

## 4. ARM Cortex-M Object Footprint & `.bss` Pruning

Measured on `memory.o` (`arm-none-eabi-gcc -std=c11 -Os -Wall -Wextra -Werror -ffunction-sections -fdata-sections`):

| Build Target & Config | `.text` (B) | `.data` (B) | `.bss` (B) | Notes |
| :--- | ---: | ---: | ---: | :--- |
| `m0_up` (Cortex-M0 UP, default heap only) | `3,049` | `4` | `265` | Zero static slab `.bss`; zero `OPEN_SLAB` state |
| `m0_tickless` (Cortex-M0 UP + `MINI_OS_TICKLESS_IDLE=1`) | `3,049` | `4` | `265` | Identical allocator footprint |
| `m3_openbm_mpu` (Cortex-M3 + `CONFIG_OPEN_SLAB=1` + `MPU=1` + `TICKLESS=1`) | `4,607` | `8` | `329` | `+64 B` `.bss` for bitmap zone heads & bloom mask; `0 B` static slab `.bss` |
| `m4_slab_static` (Cortex-M4F + `CONFIG_MINI_OS_SLAB_STATIC=1` + `TICKLESS=1`) | `2,950` | `4` | `5,450` | Auto `5,120 B` (`5 KiB`) `.bss` slab array + `mini_os_slab_t` control block |
| `m7_both_up` (Cortex-M7 UP + `OPEN_SLAB=1` + `MINI_OS_SLAB_STATIC=1`) | `4,790` | `8` | `5,514` | Coexisting dynamic 16 B bitmap zone + built-in static `.bss` slab |
| `m7_openbm_smp` (Cortex-M7 SMP `CPU_NUM=2` + `CONFIG_OPEN_SLAB=1`) | `4,725` | `8` | `345` | Includes SMP spinlock fields in `s_mini_os_heap_pool` |

Verified on `-m32` `nm` symbol output:
- Without `CONFIG_MINI_OS_SLAB_STATIC`: `.bss = 296 B` (`DEFAULT`) / `356 B` (`OPEN_BM`), and `s_mini_os_slab_static_mem` is absent (`0 B`).
- With `CONFIG_MINI_OS_SLAB_STATIC=1`: `.bss = 5,512 B` with `0x1400` (`5,120 B`) `s_mini_os_slab_static_mem` by default, scaling cleanly to `0x2000` (`8,192 B`, total `.bss = 8,584 B`) when `-DCONFIG_MINI_OS_SLAB_STATIC_SIZE=8192` is passed.

---

## 5. Verification Matrix

| Suite / Platform | Configurations Verified | Checks & Outcome |
| :--- | :--- | :--- |
| Host `-m64` ASan + UBSan (`-Werror`) | `DEFAULT`, `SLAB_STATIC` | `2,296 passed, 0 failed` |
| Host `-m64` ASan + UBSan (`-Werror`) | `OPEN_BM`, `BOTH` | `4,711 passed, 0 failed` |
| Host `-m32` (`-O2 -Werror`) | `DEFAULT`, `SLAB_STATIC` / `OPEN_BM`, `BOTH` | `2,296 passed` / `4,711 passed`, `0 failed` |
| Host `-m64` 4-thread SMP ASan (`pthread`) | `BOTH` + `HOST_TEST_SMP=1` (`4 x 30,000` ops) | `4,720 passed, 0 failed` |
| Bare-metal Cortex-M7 QEMU (`mps2-an500`) mem-only | `DEFAULT` / `OPEN_BM + SLAB_STATIC` | `2,296 passed` / `4,711 passed`, `0 failed` |
| Full QEMU Cortex-M7 kernel suite (`test/qemu/run.sh`) | 11 kernel phases | `236 pass, 0 fail (982 ticks)` |
| Full Renode 4-core SMP suite (`test/smp/run.sh`) | 12 multi-core SMP cases | `45 pass, 0 fail (629 ticks)` |
