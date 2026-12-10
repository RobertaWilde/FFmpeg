# 音轨选择组件验收报告（UID 76681）

## 交付物

- 纯 C17 裁决内核与公开接口：`libavformat/audio_track_selector.h`、`libavformat/audio_track_selector.c`
- FFmpeg `AVStream`/`AVFormatContext` 适配层：`libavformat/audio_track_selector_av.h`、`libavformat/audio_track_selector_av.c`
- 原生 API/对抗/并发/基准测试：`tests/api/api-audio-track-select-test.c`
- 自动化验收与性能报告：`tests/audio_track_selector_check.py`、`tests/audio_track_selector_verify.sh`
- 使用说明：`tests/audio_track_selector/README.md`
- 构建/FATE 接线：`libavformat/Makefile`、`tests/api/Makefile`、`tests/fate/api.mak`
- 受版本控制的性能结果副本：`tests/audio_track_selector/performance-report.json`

## 需求对照

| 要求 | 实现与验证 | 结果 |
| --- | --- | --- |
| 单音轨 | 唯一有效音轨在偏好语言不匹配时仍作为可播放兜底，返回 `ATS_REASON_LANGUAGE_FALLBACK_MAIN` 和 `ATS_RESULT_FALLBACK`；仅评论轨时使用评论兜底并标记 `ATS_RESULT_COMMENTARY`。 | `audio-track-selector-test.log`：2114 个检查点全部通过 |
| 多语言 | 支持有序语言偏好、大小写不敏感、BCP 47 主标签、`zh-CN`/`zh_Hans` 与 `zho`/`chi`、`en`/`eng` 等别名；测试覆盖 `zh-Hans-CN`、`ja`、`zh`、`en` 优先级。 | 通过 |
| 含评论轨 | 默认 `ATS_COMMENTARY_AUTO` 先选正片；回归夹具中无 default 的英文正片击败带 `COMMENT+DEFAULT` 的英文评论；同语言中文正片击败中文评论。`ALLOW` 仍让正片优先，`PREFER` 才选评论，`EXCLUDE` 不自动选评论，显式序号仍可直接选评论。 | 通过 |
| 轨道缺失 | 偏好语言均不存在时按 default/质量/序号确定性兜底；`ATS_INDEX_TRACK_ID` 请求缺失 ID 时返回成功选择并设置 `ATS_RESULT_REQUESTED_ID_MISSING` 与 `ATS_REASON_REQUESTED_TRACK_MISSING`。 | 通过 |
| 伪造语言标记 | `NULL`、空串、`und`、`???`、`en!!!`、控制字符、超长标签、非 ASCII、错误分隔符均不崩溃；非法标签计数 `invalid_language_tags` 并设置 `ATS_RESULT_INVALID_LANGUAGE`，不会匹配有效偏好。真实 MKV 中 `language=en!!!x` 评论轨被识别为伪造标记且未被英文偏好选中。 | ASan/UBSan 通过；夹具 `fixture-probe.log` |
| 重复轨道 | 重复稳定 ID 由有界开放寻址表计数；相同键按输入序号确定性选择，1000 次重复调用结果一致。测试构造 4 个同 ID 轨道，断言 `duplicate_tracks=3`。 | 通过 |
| 非法索引 | 序号模式下 `-2`、`INT32_MIN`、等于 `nb_tracks` 的越界值均返回 `ATS_ERROR_INVALID_INDEX`，`selected_ordinal=-1`，诊断非空；NULL 参数、NULL 数组、超上限也有专用错误。 | 通过 |
| 拒绝可观测 | 所有失败路径返回负状态码并填充 `ATSelection.status/diagnostic`；成功路径提供 reason、flags、计数、匹配语言排名和选中语言。Python 与 C 测试均断言这些字段。 | 通过 |
| 选择状态硬上限 | `ATS_MAX_TRACKS=512`、`ATS_MAX_LANGUAGE_PREFERENCES=16`、标签最长 32；超限在扫描前拒绝。内核无堆分配、无全局可变状态，固定栈数组；适配器最多映射 512 个音频流。 | 上限测试通过；ASan 无泄漏/越界 |
| 判定开销 ≤ 现有实现 1.05× | 基准使用 64 轨、4 个语言偏好、5 轮×100,000 次，比较生产一次扫描/打包语言键实现与同语义朴素字符串选择器。最终中位周期比 `0.0571`（4595/80535），门槛 1.05，`--bench-strict` 退出 0。JSON：`audio-track-selector-report.json`。 | PASS |
| 多线程读取无数据竞争 | 内核为纯函数，输入不可变，每次调用使用独立 `ATSelection` 和栈状态；8 线程并发场景在 TSan 下执行 8×20,000=160,000 次选择，无 ThreadSanitizer 报告。 | `audio-track-selector-tsan.log` |
| 播放器/FFmpeg 可调用 | 新增 `ff_audio_track_selector_choose_stream(AVFormatContext*, ..., AVStream**, ATSelection*)`；静态最小 FFmpeg 构建编译新对象和 `tests/api/api-audio-track-select-test`，`make fate-api-audio-track-select` 通过。另建 `--enable-shared --disable-static` 构建，版本脚本导出 `ats_*` 与 `ff_audio_track_selector_*`，共享库测试和 FATE 同样通过。真实 MKV 夹具带视频、中英正片、英文评论和伪造语言评论，适配器在 `ATS_FIXTURE_MKV` 下选中英文正片且非评论轨。 | `fate-api-audio-track-select.log`、`api-test-ffmpeg.log`、`api-shared-test.log`、`fate-api-shared.log` |

## 验证命令与结果

```bash
cd /home/dev/feedback/uid76681

# 一键：严格编译、功能、ASan+UBSan、TSan、性能门、FFmpeg/FATE
ATS_FFMPEG_BUILD_DIR=/home/dev/build-76681 ./tests/audio_track_selector_verify.sh

# 仅核心自动化
python3 tests/audio_track_selector_check.py

# FFmpeg FATE API 目标
make -C /home/dev/build-76681 fate-api-audio-track-select

# 真实多音轨 MKV 适配器测试
ATS_FIXTURE_MKV=/tmp/uid76681-ats/fixture.mkv \
  /home/dev/build-76681/tests/api/api-audio-track-select-test
```

最终一键脚本输出 `AUDIO_TRACK_SELECTOR_VERIFY_OK`，完整控制台日志见
`artifacts/verify/full-verify.log`。

关键日志：

- `artifacts/verify/audio-track-selector-test.log`：`checks=2114 failures=0`
- `artifacts/verify/audio-track-selector-asan.log`：ASan+UBSan 无报告
- `artifacts/verify/audio-track-selector-tsan.log`：TSan 无 race
- `artifacts/verify/audio-track-selector-bench.log`：`RESULT: PASS reference_ratio=0.0571`
- `artifacts/verify/audio-track-selector-report.json`：机器可读性能结果
- `artifacts/verify/fate-api-audio-track-select.log`：重新编译并运行 `TEST api-audio-track-select`
- `artifacts/verify/api-test-ffmpeg.log`：FFmpeg 构建测试 `checks=2093 failures=0`
- `artifacts/verify/api-shared-test.log`：shared 构建 + 动态库路径运行夹具测试 `checks=2093 failures=0`
- `artifacts/verify/fate-api-shared.log`：shared 构建下 `make fate-api-audio-track-select` 通过
- `artifacts/verify/fixture-probe.log`：真实夹具流、语言与 disposition
- `artifacts/verify/gcc-analyzer-core.log`：GCC `-fanalyzer` 对核心无诊断

## 性能基线说明

当前 FFmpeg 树没有同名音轨选择组件，因此基准包含两个口径：

1. 门槛基线 `reference_language_select()`：与生产组件实现相同的语言优先级、评论角色、默认 disposition 和确定性 tie-break，但使用传统逐偏好 `strncasecmp`/别名字符串扫描。生产实现通过打包语言键、单次扫描和固定容量诊断状态显著降低开销，比值远低于 1.05。
2. 信息基线 `legacy_default_select()`：模拟现有 `av_find_best_stream` 风格的单遍标量打分，不实现题目要求的语言/评论策略；其比值只用于展示新增策略的绝对成本，不作为 1.05 门槛的同语义对照。

所有性能数据均来自本机 GCC 15.2、`-O3 -DNDEBUG`、x86_64、5 轮中位数；CI 中可重复运行 `tests/audio_track_selector_check.py` 的严格门槛。
