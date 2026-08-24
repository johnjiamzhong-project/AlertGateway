# YOLO11n 4K 单路测试报告

更新时间：2026-08-05
分支：`experiment/yolo-v11`
测试目标：在不影响生产配置的前提下，验证 YOLO11n 六类 INT8 模型的 4K 单路完整链路，并与
YOLO11s 候选进行速度和精度对比。

## 1. 测试范围与固定条件

- 输入：SRS 中的 `rtmp://192.168.0.168/live/testsrc2`，H.264，3840×2160，30 FPS。
- 输出：固定单路地址 `rtmp://192.168.0.168/live/alertgateway`，3840×2160 H.264 Main。
- 板端链路：`h264_rkmpp` 硬解/NV12 → RGA/预处理 → RKNN NPU → MPP 编码 → RTMP。
- 板端 governor：CPU/NPU 为 `performance`；离线 benchmark 使用 `core=012` 和 SRAM。
- 模型输入：640×640，NHWC，INT8。
- 类别：`cell phone`、`cup`、`keyboard`、`mouse`、`laptop`、`book`。
- 历史稳定性基线使用 `infer_every_n_frames=4`；本次针对观看反馈更新的单路候选使用
  `infer_every_n_frames=1`，每个取到的最新输入帧都尝试调用 NPU，但实际刷新率仍由整条
  4K 供帧/预处理/RKNN 链路决定。
- 数据集：
  - 训练/验证：`/home/rambos/datasets/alertgateway_4k_photo_20260718/train_val_frozen/`，
    408 张 train、82 张 val。
  - final test：`/home/rambos/datasets/alertgateway_4k_photo_20260718/final_test_annotation_20260719/`，
    166 张图片、221 个框，测试过程中未修改。
- 数据隔离：train/val 图像哈希无重叠；final test 与 train、val 和 keyboard challenge 均无精确重复，
  只用于最终一次性评估，不参与训练、候选选择或调参。六类定义固定为项目现有顺序，final test
  由人工标注并通过 YOLO 格式、类别和坐标范围校验。

## 2. 训练过程与数据记录

### 2.1 YOLO11s 对照训练

本轮先使用 Ultralytics assets `v8.4.0/yolo11s.pt` 作为官方 YOLO11s 初始权重，沿用上述
六类冻结 train/val 数据，训练 20 epoch、640×640、batch 4。验证集结果为 Precision 80.2%、
Recall 78.5%、mAP50 82.7%、mAP50-95 59.2%。根据验证集固定 YOLO11s 候选后，才在 untouched
final test 上执行一次有效评估，结果为 Precision 82.5%、Recall 75.8%、mAP50 85.52%、
mAP50-95 53.69%。训练权重和中间产物均保存在 `/tmp/alertgateway_yolo11_4k/`，未覆盖仓库或
已有 YOLOv8 模型。

### 2.2 YOLO11n 训练

沙箱内没有 GPU 设备节点，首次使用 `--device 0` 时 PyTorch 报告 CUDA 不可用。随后在沙箱外
确认训练环境为 `torch 2.4.0+cu121`、CUDA 可用、显卡为 `NVIDIA GeForce GTX 1650 SUPER`，
因此使用独立目录重新训练，未使用此前中断的 CPU 训练目录。

训练条件：官方 YOLO11n 权重、20 epoch、640×640、batch 4、CUDA:0。训练产物：

```text
/tmp/alertgateway_yolo11_4k/runs/yolo11n_4k_photos_20e_cuda/weights/best.pt
```

训练验证集结果：

| Precision | Recall | mAP50 | mAP50-95 |
|---:|---:|---:|---:|
| 75.2% | 79.6% | 80.4% | 61.3% |

## 3. final test 精度评估

YOLO11n 在 untouched final test 上只执行一次有效评估，结果如下：

| Precision | Recall | mAP50 | mAP50-95 |
|---:|---:|---:|---:|
| 77.5% | 77.3% | 86.05% | 54.35% |

六类 AP50 依次为：

```text
cell phone 73.25%   cup 81.57%   keyboard 81.13%
mouse      96.11%   laptop 86.91% book     97.37%
```

与同一 final test 上的 YOLO11s 对比：

| 模型 | Precision | Recall | mAP50 | mAP50-95 |
|---|---:|---:|---:|---:|
| YOLO11s | 82.5% | 75.8% | 85.52% | 53.69% |
| YOLO11n | 77.5% | 77.3% | 86.05% | 54.35% |

本次 n 的 Precision 较低，但 Recall、mAP50 和 mAP50-95 均不低于 s。由于这是独立训练结果，
不能据此断言 n 在所有数据集上都比 s 准；n 主要优势仍是更低的计算量和更低的板端延迟。

## 4. ONNX 与 INT8 RKNN 转换

本轮没有进行 QAT（Quantization-Aware Training）。YOLO11s/YOLO11n 均采用普通浮点训练，先导出
普通浮点 ONNX，再使用 Rockchip 官方 `rknn-toolkit2` 配合校准集做 PTQ INT8 转换；因此这里的
ONNX 不是带第三方 fake-quant/QDQ 节点的量化 ONNX。

YOLO11n 导出 ONNX 后，标准输出为 `[1, 10, 8400]`。转换时保留两个独立解码节点：

```text
box:   /model.23/Mul_2_output_0       [1, 4, 8400]
class: /model.23/Sigmoid_output_0     [1, 6, 8400]
```

使用 `yolo11_decoded` 输出布局转换，避免 box 和 class 共用同一个 INT8 scale。产物为：

```text
/tmp/alertgateway_yolo11_4k/yolo11n_4k_int8.rknn
```

转换结果：

- 文件大小：4,793,255 bytes。
- 输入：1×640×640×3 NHWC INT8。
- 输出：1×4×8400 和 1×6×8400 INT8。
- box/class scale：`2.53664` / `0.00390128`。
- 转换工具确认所有层均为 INT8，没有 float/fp16 fallback。
- 隔离运行配置：`config/config_4k_yolo11n_candidate.json`。

## 5. 板端离线 benchmark

使用同一板端、`core=012`、SRAM、warmup 50 次、测量 300 次，命令口径为：

```text
rknn_benchmark yolo11n_4k_int8.rknn \
  --warmup 50 --runs 300 --core 012 --sram \
  --output-mode float --postprocess yolo11 --no-perf-query
```

结果：

| 阶段 | 平均耗时 |
|---|---:|
| inputs_set | 0.174 ms |
| rknn_run_wall | 19.779 ms |
| outputs_get | 0.197 ms |
| YOLO11 后处理 | 0.195 ms |
| run + get + postprocess | 20.171 ms |

输出数量、形状、量化类型和六类后处理均通过。

## 6. 4K SRS 完整链路

使用 `tools/test/run_4k_full_inference_on_board.sh` 做 60 秒隔离验证。脚本只上传本轮候选
二进制、配置和模型，均使用唯一临时路径；SRS 保持手动启动，脚本没有启动、停止或重启 SRS。

板端实际记录 400 条推理样本：

| 阶段 | 平均耗时 |
|---|---:|
| CPU | 10.9918 ms |
| copy | 0.0563 ms |
| NPU | 20.6989 ms |
| cnv/预处理 | 0.4385 ms |
| total | 32.1855 ms |

链路结果：

- 输入流和结果流均成功变为 active。
- 稳定运行窗口输入、编码和输出约 30 FPS。
- 结果流约 18 Mbps，SRS 确认 3840×2160 H.264 Main。
- `enc_drop=0`、`put_fail=0`、`out_drop=0`、`write_fail=0`，没有持续队列积压。
- MQTT 连接正常；未发现解码、RGA、RKNN、MPP、RTMP 或 MQTT 错误。
- 历史基线中的 `infer_drop` 约 24–31/10 秒，是 `infer_every_n_frames=4` 时 `push_latest()`
  替换旧检测帧的队列统计，不是编码或 RTMP 输出丢帧。
- FFmpeg 停止输入时的 `Failed to update header with correct duration/filesize` 是 FLV 收尾提示，
  不属于 AlertGateway 运行错误。

### 6.1 2026-08-05 180 秒稳定性复测

在同一板端、同一输入视频、同一 `config/config_4k_yolo11n_candidate.json` 和同一固定单路
RTMP 地址下，使用 `tools/test/run_4k_full_inference_on_board.sh` 重新运行 180 秒。候选
RKNN 通过 `MODEL_LOCAL` 上传到板端独立路径，测试结束后自动清理，没有覆盖生产模型或配置。

本轮共记录 1212 条推理样本，均值如下：

| 指标 | 均值 |
|---|---:|
| CPU | 11.685 ms |
| copy | 0.056 ms |
| NPU | 20.875 ms |
| cnv/预处理 | 0.477 ms |
| total | 33.093 ms |

稳定性结果：

- 输入、编码和结果流稳定在约 30 FPS；启动阶段首个窗口约 27 FPS，之后恢复到约 30 FPS。
- 全部 Pull/Encode/Stream 窗口的 `enc_drop`、`put_fail`、`out_drop`、`write_fail` 均为 0，队列无持续积压。
- SRS 运行期间确认输入为 H.264 High 3840×2160、结果为 H.264 Main 3840×2160，结果码率约 18 Mbps。
- 本轮历史配置的 `infer_drop` 仍是 `infer_every_n_frames=4` 下 latest mailbox 覆盖旧推理帧的统计，
  不是视频输出丢帧。
- 测试结束后板端 AlertGateway、候选 RKNN 和临时文件均已清理，SRS streams 恢复为空。

本轮补充确认了 YOLO11n 单路 4K 链路的 180 秒稳定性，但没有替代用户人工观看验收，也没有
切换生产模型或进入双路/多路测试。

### 6.2 2026-08-05 人工观看反馈与同源抽帧诊断

用户在继续观看 YOLO11n 结果流时反馈：整体识别率偏低，小目标和部分大目标均有漏检。针对
该反馈，先用同一输入视频和同一组参数完成 YOLO11s 120 秒对照，使用正确的
`config/config_4k_yolo11_candidate.json` 与 `yolo11s_4k_int8.rknn`，没有调整阈值或跟踪参数。

| 指标 | YOLO11n 观看窗口 | YOLO11s 对照 |
|---|---:|---:|
| 推理样本数 | 793 | 801 |
| `objs:0` | 25 | 39 |
| `objs:1` | 300 | 304 |
| `objs:2` | 294 | 266 |
| `objs:3` | 169 | 172 |
| `objs:4` | 5 | 19 |
| `objs:5` | 0 | 1 |
| 每次推理平均目标数 | 1.784 | 1.788 |

YOLO11s 的 NPU/总耗时约为 33/44 ms，YOLO11n 约为 21/32 ms；两轮输入、编码、输出均约
30 FPS，`enc_drop`、`put_fail`、`out_drop`、`write_fail` 均为 0。因此只换大模型没有改善
这段视频的实际识别表现，也没有发现推流链路导致漏检。

随后从 82.92 秒源视频抽取 0、18、36、54、72 秒画面，用训练得到的主机 YOLO11n/YOLO11s
权重以同样的 640 输入、`conf=0.25` 推理。原始权重已经出现与板端观看一致的现象：手机/鼠标
在多个画面中漏检，手机还会被判成 laptop，键盘会出现过宽或重复框；把阈值降到 0.05 只能在
少数画面找回低分鼠标/手机，同时引入更多弱误检，不能作为根治方案。由此确认当前主要问题是
训练数据对实际视频视角、尺度和背景的泛化不足，640×640 全画面缩放进一步放大小目标损失；
不是 RTMP、MPP、RKNN 输出获取或当前跟踪参数单独造成的。

本轮对照日志：

```text
/tmp/alertgateway_4k_full_1785918340_3497/board.log
/tmp/alertgateway_4k_full_1785918687_3824/board.log
```

完整板端日志：

```text
/tmp/alertgateway_yolo11_4k/board_run_yolo11n/board.log
/tmp/alertgateway_yolo11_4k/board_run_yolo11n/publisher.log
/tmp/alertgateway_yolo11_4k/board_run_yolo11n/srs_watch.jsonl
```

### 6.3 2026-08-05 推理刷新率与性能定位复测

针对“识别率低、推理帧率低”的观看反馈，使用同一 3840×2160@30 输入和 YOLO11n INT8，
将单路候选改为 `infer_every_n_frames=1`，并关闭只用于诊断的
`stream.render_overlap_audit`。正常的检测框文字、MQTT 上报和固定单路 RTMP 地址均保留。

最终候选日志为：

```text
/tmp/alertgateway_4k_full_1785927826_8123/board.log
```

新增的低频 `InferStats` 将“推理线程实际完成帧率”与单次推理段分开统计。启动窗口过后，
实际推理刷新约 `19.2–20.4 FPS`（约 `20.2 FPS`），推理段约 `31–32 ms`；输入、编码和
结果流稳定约 `30 FPS`。`enc_drop`、`put_fail`、`out_drop`、`write_fail` 均为 0，且没有
`RenderOverlap` 刷屏。原来的 `infer_every_n_frames=4` 在 30 FPS 输入下理论上只有约 7.5
次/秒，历史日志实际约 6.6 次/秒；因此这次配置调整确实提高了检测刷新率，但受 4K 上游
供帧、预处理和 RKNN 总耗时限制，不能宣称达到 30 FPS 逐帧推理。

同时做过一次单路 `DRM_PRIME` DMA-BUF 探索：预处理约从 10–12 ms 降到约 6.5 ms、编码
平均耗时约从 18.4 ms 降到约 15.8 ms，但硬解 buffer 生命周期引入了额外供帧背压，实际
推理刷新没有改善，因此没有把该路径作为默认配置。默认仍使用已验证的 NV12 路径。

代码还将每次推理的五个浮点耗时日志限频到每约 30 个输入帧一条，并保留 `InferStats` 的
10 秒统计，避免日志格式化/刷写干扰推理线程。`render_overlap_audit` 的默认值也改为关闭，
需要排障时再在配置中显式开启。

本轮没有降低生产配置的识别门槛，也没有切换生产模型。识别漏检的根因仍是同源抽帧已经
复现的训练数据/视角/尺度泛化不足，以及 640×640 全画面缩放对小目标的信息损失；下一步
应补充手机、鼠标、键盘和 laptop 的视频视角 hard examples，重新训练并用独立 final test
验收。单纯把置信度降到 0.05 只能找回少量低分框并增加弱误检。

### 6.4 2026-08-06 视频域 hard examples 微调

针对上述观看反馈，保留原照片 `train_val_frozen` 的 408 张 train、82 张 val，加入两段
此前未参与训练的人工复核视频标注：`supplement_annotation` 83 张进入 train，
`annotation` 67 张进入 val。冻结 final test 的 166 张图片只做 SHA-256 去重校验，没有复制
到训练集；准备和训练脚本为：

```text
tools/dataset/prepare_yolo11_hard_examples.py
tools/dataset/train_yolo11_hard_examples.py
```

混合数据集共 491 张 train、149 张 val。硬例候选权重为：

```text
/tmp/alertgateway_yolo11_4k/runs/yolo11n_hard_mix_20e_20260806/weights/best.pt
```

在固定 `conf=0.25`、IoU=0.50 的标签配对评估下，原模型与候选的结果为：

| 数据集 | 原模型 P/R | hard-mix P/R |
|---|---:|---:|
| 131410 视频硬例验证 | 87.4% / 53.6% | 94.0% / 66.1% |
| 原照片 val | 63.4% / 75.7% | 86.9% / 83.5% |
| 独立 131553 诊断集 | 81.6% / 42.2% | 80.4% / 50.8% |
| 独立键盘挑战集 | 50.0% / 38.5% | 69.2% / 69.2% |

改善并不均匀：`131410` 上手机召回仍为 0%、键盘仅 4.2%，所以已有图片足够完成第一轮
有效微调，但还不足以覆盖所有真实视角。需要继续补充类似视角的手机/键盘 hard examples，
而不是仅靠降低置信度解决。

候选在冻结 final test 上执行一次有效 CPU 评估，结果为 Precision 89.2%、Recall 81.8%、
mAP50 90.3%、mAP50-95 56.7%；原 YOLO11n 基线为 77.5%、77.3%、86.05%、54.35%。候选
因此通过主机精度门禁。

官方 Ultralytics 导出 ONNX 时，仓库中的旧 Rockchip 定制 fork 因不识别 YOLO11 的 `C3k2`
而失败；随后使用同一官方训练环境成功导出，再按 `yolo11_decoded` 进行 INT8 转换。候选
产物和转换日志为：

```text
/tmp/alertgateway_yolo11_4k/yolo11n_hard_mix_20260806.onnx
/tmp/alertgateway_yolo11_4k/yolo11n_hard_mix_20260806_int8.rknn
/tmp/alertgateway_yolo11_4k/yolo11n_hard_mix_20260806_convert.log
```

RKNN 约 4.6 MB，转换报告确认无 float/fp16 fallback。板端使用 `core=012`、SRAM、50 次
warmup、300 次测量，结果如下：

| 阶段 | mean | median | P90 |
|---|---:|---:|---:|
| `rknn_run_wall` | 20.085 ms | 20.251 ms | 20.348 ms |
| `outputs_get` | 0.249 ms | 0.270 ms | 0.282 ms |
| YOLO11 后处理 | 0.250 ms | 0.276 ms | 0.284 ms |
| `run_get_post` | 20.584 ms | 20.802 ms | 20.904 ms |

随后使用同一 hard-mix RKNN 完成 60 秒 4K 单路 SRS 回归，日志为：

```text
/tmp/alertgateway_4k_full_hard_mix_20260806_retry/board.log
/tmp/alertgateway_4k_full_hard_mix_20260806_retry/publisher.log
/tmp/alertgateway_4k_full_hard_mix_20260806_retry/srs_watch.jsonl
```

`yolo11_decoded` 初始化成功；输入、编码和结果流约 30 FPS，结果码率约 17.8–18.2 Mbps，
`enc_drop=0`、`put_fail=0`、`out_drop=0`、`write_fail=0`。稳定窗口 `InferStats` 约
18.1–21.9 FPS，平均推理段约 29.8–32.1 ms。`infer_drop` 是 latest mailbox 覆盖统计，不是
编码或 RTMP 丢帧。SRS 收尾为 `streams=[]`，板端进程和临时 benchmark 文件均已清理。
生产模型、生产配置和 RTMP 地址均未修改。

随后用相同候选完成 180 秒隔离复测，日志为：

```text
/tmp/alertgateway_4k_full_hard_mix_20260806_180s/board.log
/tmp/alertgateway_4k_full_hard_mix_20260806_180s/srs_watch.jsonl
```

SRS 结构化快照的稳定窗口结果流平均约 `29.87 FPS`（`28.48–30.38 FPS`）、
`17.624–18.126 Mbps`，3840×2160 H.264 Main 持续 active；各统计中的
`enc_drop`、`put_fail`、`out_drop`、`write_fail` 均为 0。少数板端汇总行因多个线程同时写日志
发生同行交错，稳定性判断以 SRS 快照和未交错统计行交叉确认；收尾后 SRS 恢复 `streams=[]`。

## 7. 与 YOLO11s 的板端对比

| 指标 | YOLO11s | YOLO11n | n 相对 s |
|---|---:|---:|---:|
| 4K 实流 CPU | 11.485 ms | 10.992 ms | 略降 |
| 4K 实流 NPU | 34.380 ms | 20.699 ms | 下降约 39.8% |
| 4K 实流总耗时 | 46.392 ms | 32.186 ms | 下降约 30.6% |
| RKNN 大小 | 约 11.8 MB | 约 4.8 MB | 明显降低 |

YOLO11n 去掉的不是检测功能，而是减少了 YOLO11 网络的宽度/深度；两者仍使用同一
`yolo11_decoded` C++ 后处理和同一六类输出协议。

## 8. 清理与最终结论

- 板端候选进程已退出，SRS API 收尾为 `streams: []`。
- 板端模型目录中的临时 YOLO11n 文件、离线 benchmark 模型和 benchmark 二进制均已删除。
- 测试期间没有替换生产模型或修改默认生产配置；候选模型始终保留在隔离临时路径。
- YOLO11n 已通过当前精度、延迟和 4K 单路完整链路门槛，当前作为 YOLO11 首选单路候选。
- YOLO11s 保留为精度对照；只有实际观看发现 n 的小目标漏检不可接受时，才继续执行计划中的
  `yolo11_raw` DFL 输出优化或回退到 s。

本报告中的 final test 结果只反映这一次冻结数据上的候选比较，不代表模型对所有背景、距离、
光照和遮挡条件的泛化结论；后续如需生产切换，仍应先做受控观看和独立回归。

关联文档：

- [YOLO11 性能优化计划](YOLO11性能优化计划.md)
- [项目记忆](../../PROJECT_MEMORY.md)
