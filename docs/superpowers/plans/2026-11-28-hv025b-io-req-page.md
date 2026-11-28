# HV-025b 实施计划：io_req 共享页映射与 GPA 暴露

> 设计见 [spec](2026-11-28-hv025b-io-req-page-design.md)。分支
> `feature/hv025b-io-req-page`，合入 `dev`。提交顺序：test（RED）→ feat（GREEN）→
> docs（spec/plan/report/devlog 各 1 个，合为 1 个 doc 提交）。

## 任务 1：测试先落（RED）

**文件**
- `tests/host/io_req_test.c`：增加页注册表用例。
- `tests/host/hypercall_test.c`：版本断言 0.2 → 0.3；新增 `HC_IO_REQ_PAGE` 用例
  （Service VM 查自己/对端、非 Service VM 被拒、越界 vmid、未注册页）。
- `tests/svm/cases/ioreq.c`（新）：dual SVM 用例。
- `tests/svm/expect/ioreq.txt`（新）：期望输出。
- `tests/svm/cases/hcall.c`：注释与版本断言 0.3。
- `tests/svm/expect/hcall.txt`：`version 0.2` → `0.3`。
- `Makefile`：`SVM_CASES` 加 `ioreq`；新增 `test-qemu-ioreq`（依赖
  `test-svm-dual-build`，`SVM_BIN`/`SVM_BIN2` 都指向 `svm-ioreq.bin`）并加入 `test`
  聚合。

**步骤**
1. `io_req_test` 增加：
   - `io_req_pages_init(2)` 后两张页的 16 个 slot 全是 FREE；
   - `io_req_page_get(0) != io_req_page_get(1)`；
   - `io_req_page_get(2) == NULL`（count=2）、`io_req_page_get(IO_REQ_MAX_PAGES) == NULL`。
2. `ioreq.c`：探明 self（复制 hcall 的 HC_VM_QUERY 探测）；Service VM 查 vmid 0/1，
   校验 IPA 非零且相差 0x1000；读 16 个 slot 的 `processed` 全为 3；写/读
   `reqs.mmio.address`；非 Service VM 查任意 vmid 期望 `HC_EPERM`，不访问页。
   输出固定标记（`IOREQ: ...`）；`wait_ms` 是 `hcall.c` 的 static 辅助，本用例自己
   复制一份 CNTVCT 延时（不新增共享头）。
3. 期望文件包含：两页 IPA、slot FREE、读写 OK、vm1 拒绝、`SVM IOREQ: done (x1=0x0)`。
4. 运行 `make host-test`：此刻因 `io_req_page_get`/`io_req_pages_init` 未实现而
   链接失败（undefined reference），RED 成立；记录失败原文。
5. 提交：`[tests][test] io_req: cover the shared-page registry and GPA hypercall`。

## 任务 2：实现（GREEN）

**文件与改动**
- `hypervisor/include/io_req.h`
  - `#define IO_REQ_MAX_PAGES 8U`、`IO_REQ_PAGE_SIZE 0x1000ULL`
  - `io_req_pages_init(u32 count)`、`io_req_page_get(u32 idx)` 声明。
- `hypervisor/common/io/io_req.c`
  - `static struct io_req_page io_req_pages[IO_REQ_MAX_PAGES] __attribute__((aligned(4096)));`
  - `static u32 page_count;`
  - `io_req_pages_init`：`page_count = count > MAX ? MAX : count`，逐页
    `io_req_page_init`。
  - `io_req_page_get`：`idx < page_count` 才返回指针。
- `hypervisor/include/vm.h`
  - `struct vm` 增加 `u64 io_req_base_ipa;`（Service VM 上才非零）。
- `hypervisor/common/vm/vm.c`
  - 顶部 `_Static_assert(NR_VMS <= IO_REQ_MAX_PAGES, ...)`；
  - `vm_init` 开头调用 `io_req_pages_init(NR_VMS)`；
  - 初始化 `m->io_req_base_ipa = 0`。
- `hypervisor/arch/arm64/board/qemu_virt/board.h`
  - `#define BOARD_IO_REQ_IPA 0x09100000UL`（PL011 洞内，注释保留窗口）。
- `hypervisor/arch/arm64/mmu/stage2.c`
  - `#include <io_req.h>`；
  - `stage2_init` 在 `stage2_build` **和 `CONFIG_SVM_S2PERM` fixture 之后**、
    `stage2_flush_vm` 之前：若 `m->id == 0`，对 `i < NR_VMS`
    `page = io_req_page_get(i)`；`page == NULL` 返回 `S2_EINVAL`；否则映射
    `BOARD_IO_REQ_IPA + i*IO_REQ_PAGE_SIZE` → `(u64)(uintptr_t)page`，属性
    `S2_ATTR_NORMAL_WB | S2_PROT_RW | S2_XN`；设置 `m->io_req_base_ipa`。
  - 映射失败返回错误码，VM0 不运行（既有失败路径）。
- `Makefile`
  - `HOST_HCALL_SRCS` 与 `HOST_PAUSE_CONFIRMATION_SRCS` 增加
    `hypervisor/common/io/io_req.c`，头文件依赖加 `hypervisor/include/io_req.h`
    （hypercall 表保留 `hc_io_req_page`，否则 host 链接缺符号）。
- `hypervisor/include/hypercall.h`
  - `HC_MOD_IO 2`、`HC_IO_REQ_PAGE HC_ID(HC_MOD_IO, 0)`。
- `hypervisor/common/hypercall/hypercall.c`
  - `HC_VERSION_MINOR` 2 → 3；
  - `hc_io_req_page`：参数宽度、`vm_by_id`、`io_req_page_get`、
    `caller->io_req_base_ipa` 检查；返回 `base + target->id * IO_REQ_PAGE_SIZE`；
  - 表项 `{ HC_IO_REQ_PAGE, HC_ROLE_SERVICE, hc_io_req_page }`，保持 id 升序。

**验证**
- `make host-test`，期望全 PASS（io_req 新用例、hypercall 0.3）。
- `make test`，期望 26 组 `ALL PASS`（新增 ioreq；hcall 0.3 同步）。
- `make test-linux`，期望 `Linux XVM PASS`。
- `sh scripts/check-arch-boundary.sh`，期望 PASS。
- `make test-x86-stub`（已并入 `make test`）。
- 提交：`[kernel][feat] io_req: map the shared pages and expose their GPA`。

## 任务 3：独立验证

- 派测试专家 subagent，在 `feature/hv025b-io-req-page` 的待验 commit 上独立跑：
  `make host-test`、`make test`、`make test-linux`、boundary；核对 ioreq 的 QEMU
  输出、hcall 0.3、页内容与 IPA 差值；给出原文与缺口。
- 关卡②：架构师 review 差异；不通过则修复并复验（2-strike 护栏）。

## 任务 4：文档与收尾

- `docs/reports/2026-11-28-hv025b-io-req-page.md`：commit、门禁原文、独立复核、
  已知缺口、下一步（HV-023b）。
- `docs/devlog/2026-11-28-hv025b-io-req-page.md`：页地址、hypercall 用法、Normal
  映射要求、验证证据。
- 提交：`[docs][docs] hv025b: design, plan, report and devlog`。
- 合入：`git rebase dev` → `git merge --ff-only` 到 `dev`，删除分支。
- Linear：H-147 评论证据；若页映射/GPA 已完成而唤醒/转发仍缺，保持 In Progress，
  在评论里写明剩余项。

## 完成判据

- `make host-test`、`make test`、`make test-linux` 全绿；
- dual SVM `ioreq` 正向输出 + 拒绝路径；
- 独立测试专家复核通过；
- spec/plan/report/devlog 齐全，Linear 已同步。
