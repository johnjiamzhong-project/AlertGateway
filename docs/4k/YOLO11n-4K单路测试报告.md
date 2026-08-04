# YOLO11n 4K 单路测试报告

更新时间：2026-08-04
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
- 推理调度：`infer_every_n_frames=4`；视频输出仍按约 30 FPS 运行，不代表每个输出帧都重新
  调用 NPU。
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
- `infer_drop` 约 24–31/10 秒，是 `infer_every_n_frames=4` 时 `push_latest()` 替换旧检测帧
  的队列统计，不是编码或 RTMP 输出丢帧。
- FFmpeg 停止输入时的 `Failed to update header with correct duration/filesize` 是 FLV 收尾提示，
  不属于 AlertGateway 运行错误。

完整板端日志：

```text
/tmp/alertgateway_yolo11_4k/board_run_yolo11n/board.log
/tmp/alertgateway_yolo11_4k/board_run_yolo11n/publisher.log
/tmp/alertgateway_yolo11_4k/board_run_yolo11n/srs_watch.jsonl
```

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
- 没有替换生产模型、没有修改默认生产配置、没有执行 commit/push。
- YOLO11n 已通过当前精度、延迟和 4K 单路完整链路门槛，当前作为 YOLO11 首选单路候选。
- YOLO11s 保留为精度对照；只有实际观看发现 n 的小目标漏检不可接受时，才继续执行计划中的
  `yolo11_raw` DFL 输出优化或回退到 s。

本报告中的 final test 结果只反映这一次冻结数据上的候选比较，不代表模型对所有背景、距离、
光照和遮挡条件的泛化结论；后续如需生产切换，仍应先做受控观看和独立回归。

关联文档：

- [YOLO11 性能优化计划](YOLO11性能优化计划.md)
- [项目记忆](../../PROJECT_MEMORY.md)
