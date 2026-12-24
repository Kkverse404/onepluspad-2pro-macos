# 一加平板 2 Pro 真机测试交接

优先测试组合版 `b3144ed`。它包含 #554 的 CPU 调频、#555 的 GPU 空闲和唤醒改动、修订后的 #559。三个远端 PR 未更新。当前交付的是可构建源码，尚未制作镜像或操作平板。

| 用途 | 本地分支 | 完整提交 |
| --- | --- | --- |
| 三项合测 | `candidate/pad-test` | `b3144edda1242ee433c0126be18bfdeec729a4f2` |
| 仅修订后的 #559 | `candidate/pr559` | `a76fef21e859283aa074606b4540a7482d19083b` |
| 仅 #554 和 #555，供隔离 #559 影响 | 组合版的父提交 | `17bd7e03e974cc9230020f8e559fbd56adf958dc` |
| 上游 dev 基线 | 两个候选共用 | `f28ed30f854dd3304d0c65c71bffe3bf76ce8f70` |

## 取得代码

Windows 上的组合版在 `D:\codexpg\oneplus\onepluspad-2pro-macos`，独立版在 `D:\codexpg\oneplus\pr559-validation\standalone`。本机为浅克隆。跨机器传递时，只需把同目录的 `candidates.bundle` 复制到已有上游基线的 Linux 构建机。

在项目仓库执行以下命令。把第一行改成包的绝对路径，末行使用一个尚不存在的工作目录。

```sh
bundle=/path/to/candidates.bundle
set -eu
printf '%s  %s\n' 5c5b3a5f8ddf3b09a475ebd7a5b3e2b026825aa664af885653646c7fe1182470 "$bundle" | sha256sum --check
git cat-file -e 'f28ed30f854dd3304d0c65c71bffe3bf76ce8f70^{commit}'
git bundle verify "$bundle"
git fetch --no-tags "$bundle" refs/heads/candidate/pad-test
test "$(git rev-parse FETCH_HEAD)" = b3144edda1242ee433c0126be18bfdeec729a4f2
git worktree add --detach ../pad-test-b3144ed FETCH_HEAD
```

进入新工作目录，核对 `git rev-parse HEAD` 和 `git status --short`。按仓库 `docs/BUILD.md` 的「源码构建」章节使用锁定的 SDK、KDK 和固件输入。Release 预构建包不含本次驱动改动。记录源码提交、产物校验值和实机运行版本。设备操作以用户对测试 agent 的授权为准。

这套导入命令已在 develop 的临时目录中验证。导入后的组合版通过全部 18 项 GPU 和温控主机测试。见[测试记录](evidence/README.md)和[本地 PR 说明草稿](pr559-candidate.md)。

## 真机优先项

1. **启动与恢复**。进入桌面，检查触控、显示熄屏唤醒、系统睡眠唤醒、Wi-Fi 重连、音频和充电。留意黑屏、GPU 恢复、HFI 超时和显示欠载。
2. **轻负载与突发**。固定 120 Hz，比较静置、间歇点按、连续滚动和停手后的帧时间与 GPU 频率。确认按时完成的同一刷新周期不会连续翻倍提频，轻负载结束后频率和总线能回落。
3. **超时与重负载**。比较快速滚动、持续图形负载、GPU 计算。记录长帧、掉帧、提交与完成序号、提频次数、频率、温度和功耗。主机用例已精确控制同一帧多次提交、不同截止时间及 50 ms 保持期，真机重点核查实际表现。驱动按固件确认的档位估算工作量，实际切频时刻仍需设备数据。
4. **合测与对照**。核查 #555 的空闲后首帧和唤醒，#554 的 CPU 频率、负载和温控。评估 #559 单项影响时对比 `17bd7e0` 与 `b3144ed`。评估整体效果时对比 `f28ed30`、`b3144ed` 和同机 Ubuntu，保持亮度、刷新率、环境温度、供电与负载一致。按贡献指南，对有波动的指标每组至少 5 次，记录中位数和范围。

请保存原始日志、测试条件、版本和异常复现步骤。缺少实测数据时，保留未验证标记。

## 本次接手进度

本次诊断针对 v0.15.0 暗屏时 CPU、GPU 高温和功耗异常。

### 诊断结论

- 原始暗屏数据已经证明异常真实存在。有效记录中有 48 个暗屏样本，CPU 最高 104.7°C，GPU 最高 83°C，板温最高 55.5°C，电池净放电最低约 -20.7 W。
- 设备运行时的 `machdep.sm8750_policy` 始终是 `Balanced`，GPU ceiling 为 0，IORegistry 没有 `sm8750-policy-dark-awake`。这说明当时实际加载的仍是旧版 `Sm8750Policy`，暗屏保护策略没有生效。
- 构建输出曾混入 `wt-dark-sleep` 的 `heavy-pressure` policy 对象。该对象已从本次产物中排除。重新核对后的 kernel collection、`BOOT.BIN` 和 RAM 镜像都含有 `Dark Awake` 与 `sm8750-policy-dark-awake`，没有 `heavy-pressure` 字符串。
- 进一步定位到启动封装路径。此前直接把 `boot-build-kc.py` 生成的 v2 RAM 镜像交给 `fastboot boot` 时，设备实际仍从 ESP 读取旧的 `EFI/DARWIN/BOOT.BIN`，所以运行时继续表现为旧策略。按项目启动链重新封装后，应先把当前 KC 放入 `BOOT.BIN`，再用 `boot-hook.py --no-android --bundle ... --boot-manager ...` 生成 RAM 镜像。

### 已上传分支

两个源码分支已推送到本地仓库 `D:\codexpg\oneplus\upstream-v0.15.0`。

| 分支 | 提交 |
| --- | --- |
| `feat/v15-dark-awake-saver` | `cbf4e28` |
| `feat/v15-thermal-s0-resilience` | `f6435a1` |

两个源码 worktree 在上传前均为干净状态。

### 未完成的实机验证

- 已生成正确封装的 RAM 镜像 `D:\codexpg\oneplus\erhai-macos\device-test\incoming\ram-v15-policy-correct.img`，SHA-256 为 `0D15567780539EAC93D4A2A3CCE6382E5C30676833CDA4FEB85065514B60B342`。
- 已核对 bootloader fastboot 状态。`is-userspace: no`、`current-slot: a`、`unlocked: yes`，随后 `fastboot boot` 返回 `OKAY`。
- 用户要求停止验证并带设备出门，因此没有取得正确镜像启动后的 SSH 运行态、`Dark Awake` 属性或新的暗屏遥测数据。当前不能宣称修复已经通过实机验收。
- 本次没有刷写 `boot_a`，没有擦除分区，也没有切换槽位。最后一次设备操作是 RAM-only 的 `fastboot boot`。
- 平板的测试电源配置仍未恢复，`sleep=0`、`displaysleep=0`、`disksleep=0` 保持交接时状态。

### 后续最有价值的检查

设备恢复可用后，先确认 `machdep.sm8750_policy` 已出现 `Dark Awake 1`、profile 为 `Saver`、GPU ceiling 为 342 MHz，再运行正确路径的 telemetry 暗屏采样。若这些属性仍未出现，再检查当前启动的 KCB UUID 和 ESP 中实际读取的 `BOOT.BIN`。