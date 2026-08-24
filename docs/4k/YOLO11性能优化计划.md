# YOLO11 4K 单路性能优化计划

更新时间：2026-08-06
分支：`experiment/yolo-v11`
当前候选：YOLO11n，六类，640×640，INT8 RKNN

## 一、当前基线

YOLO11s 已完成 4K 单路完整链路验证：

- 输入：3840×2160@30，`h264_rkmpp` 硬解，NV12。
- 输出：3840×2160@30，固定地址
  `rtmp://192.168.0.168/live/alertgateway`。
- 60 秒运行中输入、编码、推流约 30 FPS，无编码丢帧、RTMP 写失败或队列积压。
- 单次推理均值：CPU 11.485 ms、NPU 34.380 ms、后处理 0.470 ms、总计 46.392 ms。
- final test：Precision 82.5%、Recall 75.8%、mAP50 85.52%、mAP50-95 53.69%。

本轮 YOLO11n 候选在同一冻结数据和同一板端口径下已完成第一阶段验证：

- GPU 训练：官方 YOLO11n，20 epoch、640×640、batch 4，使用 CUDA:0；训练 val 为
  Precision 75.2%、Recall 79.6%、mAP50 80.4%、mAP50-95 61.3%。
- final test：Precision 77.5%、Recall 77.3%、mAP50 86.05%、mAP50-95 54.35%，六类 AP50
  为 73.25/81.57/81.13/96.11/86.91/97.37%。相对 YOLO11s，mAP50 和 mAP50-95 均未下降。
- 板端 300 次 benchmark：NPU `19.779 ms`，outputs_get `0.197 ms`，YOLO11 后处理
  `0.195 ms`，run+get+post `20.171 ms`；输入为 INT8，输出为 `1×4×8400`/`1×6×8400`，
  所有层均为 INT8。
- 4K SRS 60 秒完整链路：400 次推理均值 CPU `10.992 ms`、NPU `20.699 ms`、预处理/转换
  `0.439 ms`、总计 `32.186 ms`。稳定窗口输入、编码和输出约 30 FPS，输出约 18 Mbps，
  `enc_drop=0`、`put_fail=0`、`out_drop=0`、`write_fail=0`；SRS 收尾恢复为空。

因此 YOLO11n 同时通过精度和速度门槛，当前作为 YOLO11 的首选单路候选；YOLO11s 保留为精度
对照，不切换生产配置。

详细执行过程、命令、原始日志位置和清理结果见：[YOLO11n-4K单路测试报告](YOLO11n-4K单路测试报告.md)。

与现有 YOLOv8 4K RKNN 基线相比，YOLO11s 的主要差异是 NPU 变慢：

- YOLOv8：NPU 约 26.67 ms，完整推理约 38.72 ms。
- YOLO11s：NPU 约 34.38 ms，完整推理约 46.39 ms。

同一板端、`core=012`、SRAM、performance governor、100 次 benchmark 的算子分析确认：

- `exSDPAttention` 约 2.36 ms。
- 检测头 `exSoftmax13` 约 2.06 ms。
- CPU `Transpose` 约 0.74 ms。
- YOLO11 后处理反而低于 YOLOv8，因此当前不把 SRS、RGA、NMS 或输出获取作为首要优化目标。

## 二、优化顺序

### 阶段 1：YOLO11n 640 速度候选

状态：已完成（2026-08-04）。

沿用当前冻结训练集、验证集和 final test，训练 YOLO11n 六类模型，保持 640×640 输入和
`yolo11_decoded` 输出契约。完成训练后依次执行：

1. final test 精度评估。
2. ONNX 输出和 INT8 RKNN 转换检查。
3. 板端 300 次同口径 benchmark。
4. 4K 单路 SRS 60 秒完整链路验证。

阶段目标：NPU 尽量降至 30 ms 左右或以下，同时精度不能出现不可接受的下降。具体精度取舍在
候选对比后再决定，不提前替用户放宽门槛。

结果：YOLO11n NPU 约 20.7 ms，完整推理约 32.2 ms，优于 YOLO11s 的 34.4/46.4 ms，也优于
现有 YOLOv8 基线的 26.7/38.7 ms；精度门槛通过，暂不需要为保持 YOLO11s 规模而继续承担其
Attention 图的延迟。

### 阶段 1 后续：视频域 hard examples 微调

状态：已完成主机精度、INT8 转换、板端 300-run benchmark 和 60 秒单路回归。

用户观看反馈表明，冻结照片集虽然足够训练出较高的 final-test 指标，但不能覆盖实际视频的
视角、尺度和背景。为验证“补图”是否有效，保留原照片 train/val，并加入两段彼此独立的人工
复核视频标注：`supplement_annotation` 83 张进入 train，`annotation` 67 张进入 val；冻结
final test 166 张仅做 hash 校验，未复制、未参与训练。准备和训练脚本为：

- `tools/dataset/prepare_yolo11_hard_examples.py`
- `tools/dataset/train_yolo11_hard_examples.py`

硬例候选训练产物为
`/tmp/alertgateway_yolo11_4k/runs/yolo11n_hard_mix_20e_20260806/weights/best.pt`。
在同一 `conf=0.25`、IoU=0.50 的标签配对评估下：

| 数据集 | 原 YOLO11n Recall | hard-mix Recall | hard-mix Precision |
|---|---:|---:|---:|
| 131410 视频硬例验证 | 53.6% | 66.1% | 94.0% |
| 原照片 val | 75.7% | 83.5% | 86.9% |
| 独立 131553 诊断集 | 42.2% | 50.8% | 80.4% |
| 独立键盘挑战集 | 38.5% | 69.2% | 69.2% |

`131410` 上手机仍为 0% 召回、键盘为 4.2%，所以旧图片足以带来第一轮有效改善，但不能
宣称已经覆盖全部实际视角；后续仍需针对该视角补采手机/键盘等 hard examples。候选在冻结
final test 上一次有效 CPU 评估为 Precision 89.2%、Recall 81.8%、mAP50 90.3%、
mAP50-95 56.7%，高于原 YOLO11n 的 77.5%/77.3%/86.05%/54.35%，因此允许进入导出门禁。

候选已用官方 Ultralytics 导出 ONNX，再按 `yolo11_decoded` 转为 INT8 RKNN；转换日志确认
无 float/fp16 fallback。RKNN 产物为
`/tmp/alertgateway_yolo11_4k/yolo11n_hard_mix_20260806_int8.rknn`，约 4.6 MB。板端使用
`core=012`、SRAM、50 次 warmup、300 次测量，结果为：NPU mean/median `20.085/20.251 ms`，
outputs_get `0.249/0.270 ms`，YOLO11 后处理 `0.250/0.276 ms`，run+get+post
`20.584/20.802 ms`。随后使用同一 hard-mix RKNN 完成 60 秒 4K 单路 SRS 回归，结果流约
30 FPS、17.8–18.2 Mbps，`enc_drop=0`、`put_fail=0`、`out_drop=0`、`write_fail=0`，
没有切换生产模型或配置。

### 阶段 2：YOLO11s 原始 DFL 输出优化

状态：待需要时执行。

保留 YOLO11s 权重，导出检测头原始 DFL logits，将 DFL softmax、框解码移到 CPU，新增独立的
`yolo11_raw` 输出布局。目标是移除 NPU 上约 2.06 ms 的 `exSoftmax13` 以及相关转置开销，
预计节省约 2–3 ms，但必须验证检测框、类别和置信度等价性。

### 阶段 3：输入尺寸候选

状态：待执行。

依次评估 576×576、512×512。输入尺寸变化必须同步更新模型尺寸检查、letterbox 映射、RKNN
输出契约和评估脚本；每个尺寸都要重新跑 final test，重点关注 cell phone、keyboard、book
等小目标召回率。

### 阶段 4：Attention/C2PSA 结构轻量化

状态：备选。

仅当 YOLO11n 的精度或观看效果不能满足实际需求时执行。该阶段需要修改模型结构并重新训练，
精度风险和验证成本最高，不作为当前第一优先级。

## 三、统一验收口径

所有候选必须满足：

- 使用同一块板、同一 `core=012`、SRAM 和 performance governor。
- 使用同一输入视频、同一 4K 输出配置和同一 RTMP 地址。
- RKNN benchmark 至少 300 次，记录 NPU、outputs_get、后处理和总耗时。
- 完成 60 秒 SRS 完整链路，输出约 30 FPS，`enc_drop`、`put_fail`、`out_drop`、`write_fail`
  均为 0。
- final test 数据保持 untouched；未通过精度门禁的候选不得进入板端长期验证。

## 四、暂不做的方向

- 不通过降低 `infer_every_n_frames` 冒充单次推理提速；它只改变检测刷新频率。
- 不先修改 SRS、MPP 编码或 RGA；当前实测瓶颈在 YOLO11 RKNN 图。
- 不在候选确认前替换生产模型、修改默认生产配置、提交或推送分支。

## 五、下一步

阶段 1 及其第一轮视频域 hard-example 微调已完成主机和板端门禁，当前建议先做 hard-mix 结果流
的人工观看验收，并继续采集 `131410` 类似视角的手机/键盘 hard examples，避免把一次 final-test
提升误解为所有真实视频场景都已解决。不进入双路或多路。若后续必须恢复 YOLO11s 的规模或其特定类别效果，
再执行阶段 2 的 `yolo11_raw` DFL 输出优化，并重新走同一套精度、benchmark 和 SRS 门禁。
