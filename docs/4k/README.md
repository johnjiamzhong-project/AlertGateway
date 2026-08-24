# 4K 文档索引

本索引汇总 4K 拉流设计、问题复现、帧率修复、码率验证和自动化对比记录。 所有 4K Markdown 文档集中在本目录，测试产物和脚本仍保留在原有的 runs/ 和 tools/ 目录。

## 架构与方案

- [4K 拉流图像处理方案](4k_pull_stream_image_processing_plan.md): 单路 4K 流水线设计、ROI、切片和图像处理扩展点.
- [4K 准确率微调与 INT8 校准](4k_accuracy_finetune_and_int8_calibration.md): 从已有 4K 视频按 1 FPS 抽帧、标注、按视频划分数据集、WSL 微调、量化校准和板端验收的执行规范。
- [YOLO11n 4K 单路测试报告](YOLO11n-4K单路测试报告.md): YOLO11s/YOLO11n 的冻结数据、训练过程、final test、INT8 转换、板端 benchmark 和 4K 实流结果。
- [YOLO11 4K 性能优化计划](YOLO11性能优化计划.md): YOLO11s 变慢原因、YOLO11n 第一阶段结论和后续 `yolo11_raw`/输入尺寸优化边界。
- `../../tools/dataset/prepare_yolo11_hard_examples.py`、`../../tools/dataset/train_yolo11_hard_examples.py`：视频域 hard-example 数据准备与隔离微调入口；脚本只处理主机数据和 checkpoint，不自动上传或替换板端模型。
- [先单路性能、再多路并发的学习计划](4K单路性能与多路并发学习计划.md): 当前学习阶段的详细执行计划：180 秒单路基线、日志判读、单变量验收门槛与两路 PoC 边界。
- [单路、双路与多路兼容开发计划](单路双路多路兼容开发计划.md): 将单路流水线抽象为可复用的路级 pipeline，兼容旧配置并逐步支持双路和多路。
- [四路 4K H.264 硬解能力测试计划](四路4K硬解能力测试计划.md): 隔离 `h264_rkmpp` 的单路基线与四路 4K@30 并发验收，排除 NPU、缩放、叠框和编码干扰。
- `../../config/config_4k_full_inference_candidate.json`: 单路 4K 完整推理候选，保持 3840×2160 输出，使用硬解、RGA、RKNN 和 MPP 编码；ROI/Tiling 暂关闭。
- `../../config/config_multi_4ch_scheduler_4k_candidate.json`: 四路 4K 全局 NPU 调度候选，每路目标 7 FPS；硬解、ROI/Tiling 约束和固定独立输出地址已显式配置。
- `../../config/config_multi_4ch_scheduler_4k_target5_candidate.json`: 四路 4K 容量诊断档位，每路目标 5 FPS；不改变 4K 输入/输出。
- `../../config/config_multi_4ch_scheduler_4k_target4_candidate.json`: 四路 4K 稳定容量档位，每路目标 4 FPS、全局 16 FPS；通道相位为 0/62/125/187 ms，但不作为最终视觉配置。
- [4K 完整推理流水线阶段总结](4K完整推理流水线阶段总结.md): 可对外发布的阶段性总结、实测数据、瓶颈分析和后续计划。
- [4K 架构图](../architecture/alertgateway_architecture.svg): 输入源、SRS、RK3588 推理、MPP 编码和输出流程.

## 推流、帧率与码率验证

- [4K 30 FPS 码率验证](4k_30fps_bitrate_validation_20260714.md): 当前代码修改、6/12/18 Mbps 预设、修正后的板端指标和产物路径.
- [12 与 18 Mbps 画质报告](../../runs/testsrc2/quality_compare_12v18_20260714/README.md): 对齐帧、PSNR/SSIM、并排对比图、FLV 录制和板端日志.

## 自动化与测试文件

- ../../tools/test/run_compare_12v18_20260714.sh: 使用当前 30 FPS 二进制执行修正后的 12/18 Mbps 板端对比.
- ../../tools/test/run_4k_full_inference_on_board.sh: 将当前 `build/AlertGateway` 和单路 4K 候选配置隔离上传到板端 `/tmp`，验证硬解到推理、编码和 RTMP 的完整链路.
- ../../tools/test/run_4k_multi_candidate_on_board.sh: 以 `CHANNEL_COUNT=2/4` 生成多路 4K 配置子集，隔离上传当前构建并记录 scheduler、四路输入和独立结果流统计.
- ../../tools/test/evaluate_quality_compare_12v18.py: 对齐帧并计算 PSNR/SSIM.
- ../../runs/testsrc2/: 4K 配置、源视频、板端日志和抓取输出.

## 当前已验证结论

- 12 Mbps: 12007.9 kbps, 29.99 FPS, PSNR 28.4200 dB, SSIM 0.5735.
- 18 Mbps: 18087.0 kbps, 30.08 FPS, PSNR 28.4099 dB, SSIM 0.5813.
- 两组测试写入失败数和队列深度均为 0。单帧对齐样本中 18 Mbps 的 SSIM 略有优势；12 Mbps 仍是更节省带宽的选项。
- 2026-07-20 已完成单进程双路 1080p 180 秒 PoC：`dual_a` 固定推理结果输出为 H.264 Main
  1920×1080，`dual_b` 写入 159.867 秒的 1920×1080@30 FPS 本地 FLV；两路
  `enc_drop/out_drop/write_fail` 均为 0。详见[单路、双路与多路兼容开发计划](单路双路多路兼容开发计划.md)的实施状态。

## 2026-08-01 单路 4K 完整推理实流验证

- 使用当前 `build/AlertGateway` 隔离上传到板端 `/tmp`，配置为 3840×2160@30、`hardware_decode=true`、
  `infer_every_n_frames=4`、4K 输出和约 18 Mbps MPP 编码；输入为 SRS `live/testsrc2`，结果为
  legacy `live/alertgateway`。
- 60 秒实流通过：decoder 明确为 `h264_rkmpp`，`PullStats` 约 30 FPS 且 `enc_drop=0`、队列为 0；
  `EncodeStats` 约 29.7–30.4 FPS、`put_fail=0/out_drop=0`；`StreamStats` 约 29.7–30.4 FPS、
  `write_fail=0`；SRS 结果流为 H.264 Main 3840×2160。
- 本轮没有修改或重启 SRS，板端候选进程和临时文件均已清理；完整日志保留在
  `/tmp/alertgateway_4k_full_1785554254_4278/`。下一步仍需完成 180 秒稳定性基线，再进入多路调度。

## 2026-08-01 单路 4K 180 秒稳定性基线

- 180 秒运行通过，日志目录为 `/tmp/alertgateway_4k_full_1785554988_4583/`；全程 decoder 为
  `h264_rkmpp`，MQTT 线程连接 `tcp://192.168.0.168:1883`，结果流保持 3840×2160 H.264 Main。
- 17 个统计窗口中，输入/编码/输出约 30 FPS；`enc_drop=0`、`put_fail=0`、`out_drop=0`、
  `write_fail=0`，队列没有持续增长。`infer_drop` 约 20–34/10 秒是当前 latest-only 推理队列
  替换旧帧的预期行为，不是编码或输出丢帧；该配置本身还通过 `infer_every_n_frames=4` 降低 NPU
  调用频率。
- 单路 4K 完整推理的稳定性基线通过，下一步可以进入 2 路、4 路全局 NPU 调度；多路阶段仍关闭
  ROI/Tiling，并继续使用固定的独立 `channels[]` RTMP 输出地址。

## 2026-08-01 2/4 路 4K 全局 NPU 调度实测

- 新增 `tools/test/run_4k_multi_candidate_on_board.sh`，支持 `CHANNEL_COUNT=2/4`，上传当前
  构建和生成的 channel 子集到板端 `/tmp`；不复用会把输入缩放到 1080p 的旧双路脚本。
- 2 路 4K@30 运行 60 秒通过：两路均确认 `h264_rkmpp`，scheduler 每路实际约 7 FPS、
  `failures=0/stale_dropped=0`，两路结果均为独立 H.264 Main 3840×2160，编码/推流约 30 FPS，
  `enc_drop/out_drop/write_fail=0`。
- 4 路 4K@30 可以完整启动并建立四路独立 3840×2160 结果流，四路 decoder 均为
  `h264_rkmpp`，无 scheduler 执行失败、编码丢帧或 RTMP 写失败；但全局 scheduler
  `busy_ratio=0.98–0.99`，每路实际推理约 5.0–5.3 FPS（目标 7 FPS），SRS 结果在有效窗口约
  28.6–29.5 FPS，不能作为四路 4K@30 实时达标。ROI/Tiling 继续关闭，下一步先做 4K 多路容量档位
  （降低每路推理预算或验证真实 15 FPS/降输出配置），再决定是否进入图像处理扩展。
- 追加的 target=5 容量诊断保持四路 4K@30 输入和 4K 输出不变，仅将全局预算降到 21 FPS；
  scheduler 实际约 4.7–5.0 FPS、`busy_ratio=0.92–0.97`，但部分视频窗口仍降到约 27 FPS。
  说明降低 NPU 预算能让检测目标基本兑现，却不能单独消除四路解码/前处理/MPP 总负载带来的视频
  吞吐波动；原 target=7 配置仍不标记为通过。

## 2026-08-01 全局节流与固定相位错峰

- Scheduler 现在真正执行 `global_target_fps` 的全局派发周期，并按绝对时间轴推进每路周期，跳过过期 slot，避免过载后连续追赶；`model.schedule_phase_ms` 支持通道相位。
- 四路 `target=4/global=16` 90 秒实测中，每路实际约 4 FPS，`busy_ratio=0.72–0.76`，四路输出约 29.8–30.2 FPS，所有编码/推流失败计数为 0。
- 该档位证明媒体链路容量得到改善，但检测框每 250 ms 才更新一次，视觉流畅性不接受；下一步应公平复测带新节流/相位的 `target=5/global=20`。
