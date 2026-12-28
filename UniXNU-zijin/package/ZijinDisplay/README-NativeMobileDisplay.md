# NativeMobileDisplay

Mobile display driver and GPU scanout hand-off. Validates swaps, retires frames and drives the firmware framebuffer.

The CPU and GPU scanout paths share the display work loop. On SM7325, the MDSS
interrupt records INTF1 vblank, frame count and CTL0 flush state, then wakes that
work loop. With `sheng-vsync=<Hz>`, the work loop sends the original family's
vsync message from those observations. The firmware framebuffer path uses a
timer when the platform supplies no display interrupt.

On SM7325, `t733-dpu-scanout=1` maps each prepared IOSurface into display SMMU
CB4 and switches VIG0 through CTL0. CPU write-back and write-through pages use
the coherent WB MAIR entry; Normal NC pages use the NC entry. Managed RT pages
use NC when the selected `t733-managed-rt-normal=1` XNU policy applies. These
attributes come from the physical pages supplied by the IOSurface descriptor.

CB4 reads its CPU write-back page tables with outer-shareable WBWA walks,
matching the original SM7325 apps SMMU configuration. Store barriers publish
table updates before TLB synchronization and display submission. CPU-drawn
surfaces still receive their existing cache writeback. The retained IOSurface
read fence, cleared CTL flush word and (in video mode) advancing frame counter govern
when the previous surface can be released. A GPU scheduler read reservation
waits for writes to the surface's physical backing and prevents later GPU writes
while DPU scans it. A successful switch releases the previous surface's
reservation. CPU-produced surfaces are ready without a GPU writer dependency.

During each prepared mapping, `mapBuffer` consumes whole 4 KiB pages from
each contiguous range returned by [getPhysicalSegment](https://github.com/apple-oss-distributions/xnu/blob/xnu-10063.141.1/iokit/IOKit/IOMemoryDescriptor.h#L404-L414).
Bounds, attributes and empty leaves are checked per page. No addresses are
cached between frames. Sampled `T733 DPU surface: us` lines include `segments`,
the number of lookups in this mapping, and `pages`, the page-walk time in µs.

Linked into XNU by `unixnu build kernel`.

`native_legacy_frame_profile_dump` copies the latest 512 completed DPU requests
from a fixed history and prints them after releasing the history lock. The
render and presentation paths only save values. The requested GPU diagnostic
invokes this dump; collecting frame records adds no per-frame console output.

Each `T733 frame-profile:` row carries its history sequence, the native frame
ID, completion type, result, validity bits and continuous-clock microseconds.
`composition_start_us` comes from the request's type-2 timestamp at `+0x2e0`:
QuartzCore records it at the end of `begin_update`, before rendering, and its
IOMobileFramebuffer input path converts it to the continuous clock. The swap's
issued and requested presentation times retain their separate meanings.
`accepted_us` records validation, `read_fence_active_us` records the first
positive observation of the request's active IOSurface read fence, and
`producer_ready_us` records completion of the GPU writers captured for the
surface's backing. Their callback wakes the display work loop directly.

The Adreno profile matches the scanout descriptor to imported buffer backing
and selects direct writes submitted since the valid native composition start.
Each `T733 frame-write:` row names an exact submission sequence and fence for
that frame record. Offscreen work remains in the separate GPU submission
history. `gpu_complete_observed_us` is the CPU's first recorded observation that
the last matching write completed. `dpu_submit_us` is sampled immediately before
the CTL0 flush write. The actual DPU switch lies between `display_lower_us` and
`display_upper_us`, ending at the first clear-flush observation with a frame advance where the counter runs.
These observation bounds remain visible when calculating generation and display
latency. An interrupt observation includes interrupt delivery latency; the
fallback hardware poll includes its scheduling delay.

The `valid` mask uses bits 0 through 7 for composition start, issued time,
requested time, acceptance, active read fence, completed surface producer wait,
successful GPU metadata query, and DPU bounds, respectively. A zero or future
composition start is preserved in the row without its validity bit. GPU query
status and `gpu_flags` describe absent, expired, incomplete or truncated source
write metadata. The completion values are 1 for a surface, 2 for blanking, 3 for
firmware fallback, and 4 for a dropped surface. The summary states the history
capacity and overwrite count, so a capture can account for gaps.

## K154 滚动测试

### 采集

1. 记录内核版本、测试工具、低电量模式、温度和视频自动播放设置。关闭 FPS 浮层与录屏。分别测试设置列表、酷安和 B 站，尽量保持相同页面、缓存状态、亮度和手势。手指持续拖动与松手后的惯性滑动分开记录。
2. 在已有授权 USB 调试环境中，连续滚动约 5 秒，结束时立即请求一次 `gpu`，把完整输出保存在本机私有目录。每组重复三次，再仅打开原 FPS 浮层做对照。不要在滚动中持续请求日志。公开仓库没有附带完整 USB 客户端。原始日志可能含进程名和地址，优先分享工具汇总。
3. 每个文件保留一轮。工具读取最后一份 `T733 frame-profile-summary` 及其后面的九段式记录。默认最多 512 条，`--last` 可缩小窗口，避免把前一轮或切换 App 的间隔混进来。窗口内的停顿会保留。

```sh
python3.12 tools/frame-profile.py private/coolapk-off.log --last 180
python3.12 tools/frame-profile.py private/coolapk-on.log --last 180
python3.12 tools/frame-profile.py private/bilibili-off.log --last 180
```

### 判读

- 先看 `adjacent_intervals`、`excluded` 和 `history_overwritten`。只比较相邻序号、成功且仍在队列、有有效 DPU 上界的 vblank 记录。残缺、重复、空白、回退、丢弃或轮询记录都会断开区间。历史覆盖数是累计值。若合成路径不再产生 DPU 记录，不能从缺失的记录推算帧率。
- `observed_surface_fps` 用有效间隔总数除以这些间隔的总时长，代表连续 DPU 画面切换的观察值。命令模式的帧计数器可不递增，因此使用连续时钟。无法据此确定 App 独立绘制帧率或面板物理刷新率。K154 的显示代码没有按 FPS 浮层开关直接禁用直出的逻辑，但只接受单层全屏 BGRA 画面。对照时检查 `fallback`、`zijin display: layers` 和 DPU 错误日志。
- `cadence_us` 对比合成开始、交换提交、请求呈现和 DPU 观测的间隔。按 120 Hz 周期就近分组，`one` 约 8.33 ms，`two` 约 16.67 ms，`three_plus` 至少约 2.5 个周期，`sub_half` 小于半周期。若前三项已集中在两周期，先核查上游节拍、合成负载和系统状态。它们无法单独证明 App 锁 60 fps。[Apple 对显示回调频率的说明](https://developer.apple.com/documentation/quartzcore/cadisplaylink/preferredframeraterange)
- 若上游常为单周期而实际呈现不稳定，检查 `longest` 中每个长间隔末帧的 `stages_us`。`accepted_to_read_fence` 含排队，`producer_wait` 含等待命令到达和写入完成，`ready_to_submit` 含主动等候目标刷新与映射，`submit_to_observation` 含等待刷新和中断延迟。`writer_last_to_observed` 只采用可靠的直接写入记录，终点是 CPU 观察到完成的时间。各项可能重叠，不能相加或直接视为 GPU 执行时长。
- `min_us`、`max_us` 根据相邻两帧的呈现上下界并计入微秒取整得到。`minimum_over_8_33ms`、`minimum_over_16_67ms` 仅统计间隔下界已超过相应预算的次数。既有 FrameInfo 通知有提前量，不能将请求时间直接当作显示时间。
- 对照相同负载下的原版和另行构建的候选内核，检查抽样日志的 `segments`、`pages` 和 `submit`，再比较长间隔和 p95。记录同一轮可用的 DVFS 与温控读数。出现花屏、显示回退、DPU 错误或超时应停止测试并保留日志。宿主验证命令为 `python3.12 -m unittest discover -v`，页映射用例需要 C++17 编译器。
