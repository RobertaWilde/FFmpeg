# RREC 长时录制可靠性验收报告（UID 82167）

## 结论

已在 FFmpeg 中新增 `rrec`（Robust Recording Container）muxer/demuxer，并接入 FATE 与端到端检查器。最终一键检查 `6/6` 通过；连续两次 `make fate-ffmpeg-rrec-reliability` 通过；真实 4 小时时间线、4 小时文件截断恢复、tmpfs 磁盘满/fallback、并发锁和性能门限均有实测证据。

## 实现位置

- `libavformat/rrec.c`：RREC 容器、周期块索引、64 位偏移/长度、包 CRC、顺序恢复 demuxer、`flock` 互斥锁、容量预留与 fallback 续录。
- `libavformat/Makefile:529`：注册 `CONFIG_RREC_DEMUXER` / `CONFIG_RREC_MUXER` 对应的 `rrec.o`。
- `libavformat/allformats.c:424`：注册 `ff_rrec_demuxer` / `ff_rrec_muxer`。
- `tests/rrec_check.py`：真实 ffmpeg/ffprobe 端到端检查、独立二进制索引解析、崩溃/截断恢复、并发、写限制、tmpfs ENOSPC 和性能基准。
- `tests/fate/ffmpeg.mak:701`：注册 `fate-ffmpeg-rrec-reliability`，`CMP = null`。
- `doc/muxers.texi`、`doc/demuxers.texi`、`Changelog`：用户文档和变更记录。

## 需求映射

| 需求 | 验证方式与结果 |
| --- | --- |
| 长时录制可打开且索引完整 | 生成真实 `14400s` 音视频时间线：视频 `14400` 包、音频 `112501` 包，共 `126901` 个包和索引项、`496` 个块；解析器校验所有 RIDX 偏移、字段和 REND 主目录，错误数为 0；视频时间轴精确到 `14400.0s`（timebase `1/1`），音频精确到 `14400.0s`（timebase `1/8000`，末 DTS `115200000`），DTS 单调；全量解码通过。文件 `26,851,044` 字节。证据：`evidence/long-4h-report.json`、`evidence/long-report.json`。 |
| 开销不超过基线 1.1 倍 | 以 Matroska 为基线，60 秒 A/V 流复制封装 5 次中位耗时：RREC/Matroska = `0.0571/0.0598s`，比值 `0.9548`；文件字节比 `1.0538`。20 秒真实编码端到端 3 次中位比值 `1.0132`。均低于 `1.10` 门限。证据：`evidence/performance.json`、`evidence/final-report.json`。 |
| 中断后可修复 | 真实 `-re` 录制中 `SIGKILL -9` 后，ffprobe 仍读出视频/音频流和完整包；重封装为干净 RREC 后索引校验、解码通过。另将 6 秒干净文件截断到 67%，修复后得到 `133` 个包并解码通过。对 4 小时文件截断到 50%（`13,425,522` 字节）：可读 `63,488` 包（视频 `7205`、音频 `56283`），重封装 `0.58s` 得到 `63,488` 个完整索引包，ffprobe 计数一致，`16.54s` 全量解码通过。证据：`evidence/long-recovery-evidence.json`、`evidence/final-report.json`。 |
| 磁盘满时可降级 | `RLIMIT_FSIZE=256KiB` 写限制用例中录制按预期失败，已写数据仍可修复为 `314` 个包。在 `unshare -rm` 的 2 MiB tmpfs 中验证低空间预留路径：主文件写入 `RREC_TRAILER_SPACE_STOP` 干净收尾并可修复；配置 `fallback` 后继续写入备用文件，主文件 `640` 包 + fallback `346` 包 = 参考录制 `986` 包，无丢失且按流 DTS 单调。另在 256 KiB tmpfs 上设置 `reserve_bytes=0` 触发真实内核 `ENOSPC`：录制进程返回 `228`（即 `-ENOSPC` 的进程状态码），ffprobe 仍读出 `71` 视频 + `23` 音频包，重封装后计数一致。证据：`evidence/disk-report.json`、`evidence/enospc-evidence.json`、`evidence/final-report.json`。 |
| 并发写不互相破坏 | 两个不同 RREC 路径并发录制均成功且索引干净（各 `133` 包）。同一输出路径的第二个 ffmpeg 在 muxer 初始化阶段获取 `OUTPUT.rrec.lock` 失败，返回 `EAGAIN`（CLI 进程状态码 `245`），不会截断或写入活动文件；持锁者完成后新录制可正常复用路径。检查器使用唯一运行目录并通过 `flock` 探测确认锁已持有；连续两次 `make fate-ffmpeg-rrec-reliability` 均通过。证据：`evidence/fate-rrec-reliability-report.json`、`evidence/final-report.json`。 |

## 复现命令

本地使用最小组件配置完成快速构建：

```bash
./configure --disable-debug --disable-doc --disable-ffplay --disable-x86asm \
  --disable-everything \
  --enable-muxer=rrec --enable-demuxer=rrec \
  --enable-muxer=matroska --enable-demuxer=matroska \
  --enable-muxer=null \
  --enable-encoder=mpeg4 --enable-decoder=mpeg4 \
  --enable-encoder=aac --enable-decoder=aac \
  --enable-decoder=wrapped_avframe \
  --enable-parser=mpeg4video --enable-parser=aac \
  --enable-indev=lavfi \
  --enable-filter=testsrc2 --enable-filter=sine --enable-filter=aresample \
  --enable-protocol=file --enable-protocol=pipe
make -j16 ffmpeg ffprobe
```

FATE 集成目标（不要求 tmpfs 权限，约 7 秒）：

```bash
make fate-ffmpeg-rrec-reliability
```

完整端到端验收（含性能基准和 tmpfs ENOSPC；tmpfs 用例需要允许 unprivileged user namespace）：

```bash
python3 tests/rrec_check.py \
  --with-tmpfs \
  --work-dir artifacts/rrec-verify/final-validation \
  --report artifacts/rrec-verify/final-report.json
```

真实四小时时间线：

```bash
python3 tests/rrec_check.py --long \
  --work-dir artifacts/rrec-verify/long-run \
  --report artifacts/rrec-verify/long-report.json
```

## 最终运行结果

- `python3 tests/rrec_check.py --with-tmpfs ...`：`passed=6 failed=0`，耗时 `13.083s`。
- `make fate-ffmpeg-rrec-reliability`：连续两次退出码 `0`；最新 FATE 报告 `passed=5 failed=0`，耗时 `7.122s`。
- 四小时用例：`passed=1 failed=0`，总耗时 `53.572s`，其中生成 4 小时时间线 `19.38s`。
- `git diff --check`：通过。

归档的机器可读证据位于 `artifacts/rrec-verify/evidence/`。大型音视频中间文件已清理；上述 JSON 和日志保留了全部关键计数、比值与错误路径。
