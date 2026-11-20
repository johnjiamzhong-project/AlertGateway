#include "infer/InferThread.hpp"
#include <fstream>
#include <stdexcept>
#include <iostream>
#include <cstring>
#include <algorithm>
#include <map>
#include <ctime>
#include <nlohmann/json.hpp>
using json = nlohmann::json;
// 只保存引用/配置，不做任何 RKNN 或线程相关的初始化——真正的初始化都推迟到 start()，
// 这样构造对象本身不会失败，失败（模型加载不了等）统一在 start() 里抛异常处理。
InferThread::InferThread(const ModelConfig& model_cfg,
                         const DetectionConfig& det_cfg,
                         BlockingQueue<Frame>& in_queue,
                         BlockingQueue<MqttMessage>& mqtt_queue,
                         const std::string& mqtt_topic,
                         SharedDetections& shared_dets,
                         NpuInferenceSchedulerPtr npu_scheduler)
    : cfg_(model_cfg), det_cfg_(det_cfg),
      in_queue_(in_queue), mqtt_queue_(mqtt_queue), mqtt_topic_(mqtt_topic), shared_dets_(shared_dets),
      npu_scheduler_(std::move(npu_scheduler)) {}

// 析构时兜底调用 stop()，保证即使调用方忘记手动 stop，线程和 RKNN 资源也不会泄漏。
InferThread::~InferThread() { stop(); }

// 由 main 在搭好 Capture/Mqtt/Encode 之后调用一次：
// 1) load_model() 加载 .rknn 并准备好 NPU 上下文，失败则直接抛异常（main 捕获后退出）；
// 2) 按model.output_layout构造双输出或Rockchip九输出后处理器；
// 3) 初始化上报时间戳、置 running_=true，再起 run() 所在的工作线程。
// 线程起来之后 start() 立即返回，不等待第一帧推理完成。
void InferThread::start() {
    if (npu_scheduler_) {
        if (!npu_scheduler_->is_running()) {
            throw std::runtime_error("InferThread: NPU scheduler is not running");
        }
        last_report_time_ = std::chrono::steady_clock::now();
        running_ = true;
        npu_scheduler_->register_channel(
            {cfg_.channel_id, cfg_.target_infer_fps, cfg_.npu_weight},
            [this](const NpuInferenceResult& result) { on_scheduled_result(result); });
        scheduler_registered_ = true;
        thread_ = std::thread(&InferThread::run_scheduled, this);
        return;
    }

    YoloConfig yolo_cfg;
    yolo_cfg.conf_threshold   = cfg_.conf_threshold;
    yolo_cfg.iou_threshold    = cfg_.iou_threshold;
    yolo_cfg.target_classes   = cfg_.target_classes;
    yolo_cfg.model_input_size = 640;
    if (cfg_.output_layout == "decoded") {
        decoded_postprocess_ = std::make_unique<YoloPostprocess>(yolo_cfg);
    } else if (cfg_.output_layout == "rockchip_dfl") {
        rockchip_postprocess_ = std::make_unique<RockchipYoloPostprocess>(yolo_cfg);
    } else {
        throw std::runtime_error(
            "InferThread: unsupported model.output_layout: " + cfg_.output_layout);
    }

    if (!load_model()) throw std::runtime_error("InferThread: failed to load " + cfg_.path);

    last_report_time_ = std::chrono::steady_clock::now();
    running_ = true;
    thread_ = std::thread(&InferThread::run, this);
}


// 置 running_=false 让 run() 循环在下一次检查时自行退出，join 等待线程真正结束，
// 然后才释放 RKNN 资源——顺序很重要：线程没退出前不能销毁 ctx_/input_mem_，
// 否则 run() 里还在用的 NPU 句柄会变成野指针。input_mem_ 必须先于 rknn_destroy(ctx_)
// 释放（依赖同一个 ctx_）。多次调用是安全的（ctx_/input_mem_ 置空后直接跳过)。
void InferThread::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
    if (npu_scheduler_ && scheduler_registered_) {
        npu_scheduler_->unregister_channel(cfg_.channel_id);
        scheduler_registered_ = false;
        return;
    }
    if (input_mem_)  { rknn_destroy_mem(ctx_, input_mem_);  input_mem_  = nullptr; }
    if (ctx_)        { rknn_destroy(ctx_); ctx_ = 0; }
}

void InferThread::run_scheduled() {
    while (running_) {
        Frame frame;
        if (!in_queue_.pop(frame, 200)) continue;
        Frame fresher;
        while (in_queue_.pop(fresher, 0)) frame = std::move(fresher);
        if (!npu_scheduler_->submit(cfg_.channel_id, std::move(frame)) && running_) {
            std::cerr << "[Infer] scheduler submit rejected channel=" << cfg_.channel_id << "\n";
        }
    }
}

void InferThread::on_scheduled_result(const NpuInferenceResult& result) {
    if (!running_ || !result.success) return;
    shared_dets_.update(result.detections, result.frame_id, result.pts_ms,
                        result.frame_width, result.frame_height);
    std::cout << "[Infer] channel=" << cfg_.channel_id
              << " scheduler preprocess:" << result.preprocess_ms
              << " cpy:" << result.input_sync_ms
              << " npu:" << result.npu_ms
              << " cnv:" << result.output_postprocess_ms
              << " total:" << (result.preprocess_ms + result.input_sync_ms +
                                result.npu_ms + result.output_postprocess_ms)
              << " ms objs:" << result.detections.size() << "\n" << std::flush;

    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::seconds>(now - last_report_time_).count() <
        det_cfg_.report_interval_sec) {
        return;
    }
    last_report_time_ = now;
    const std::string key = summary_key(result.detections);
    if (key != last_summary_key_) {
        last_summary_key_ = key;
        mqtt_queue_.push({cfg_.channel_id, mqtt_topic_, summarize(result.detections)}, 100);
    }
}

// 把 cfg_.path 指向的 .rknn 文件读进内存，初始化 RKNN 运行时，并完成三件事：
// (a) 开 SRAM + 绑定三个 NPU 核心提升吞吐；
// (b) 查询并校验模型输出张量布局：decoded模式识别box/class，rockchip_dfl模式
//     校验三组DFL/class/score-sum共九个输出；
// (c) 预分配 zero-copy 输入用的 NPU DMA 内存并绑定；RGA/CPU 预处理结果
//     直接写入这块内存，避免再从临时 input_buf memcpy 一次。
// 任意一步出错就打印日志并返回 false，调用方 start() 会因此抛异常终止启动。
bool InferThread::load_model() {
    std::ifstream f(cfg_.path, std::ios::binary | std::ios::ate);
    if (!f) { std::cerr << "Cannot open model: " << cfg_.path << "\n"; return false; }
    size_t size = f.tellg();
    f.seekg(0);
    std::vector<char> model(size);
    f.read(model.data(), size);

    // RKNN_FLAG_ENABLE_SRAM：用片上 SRAM 做权重/特征图缓存，减少 NPU 访问片外 DDR 的延迟
    int ret = rknn_init(&ctx_, model.data(), size,
                         RKNN_FLAG_ENABLE_SRAM, nullptr);
    if (ret != RKNN_SUCC) { std::cerr << "rknn_init failed: " << ret << "\n"; return false; }

    std::cout << "rknn_init OK (SRAM)\n" << std::flush;

    // 绑定全部 3 个 NPU 核心做多核并行推理（RK3588S 共3核）
    ret = rknn_set_core_mask(ctx_, RKNN_NPU_CORE_0_1_2);
    if (ret != RKNN_SUCC) {
        std::cerr << "rknn_set_core_mask(RKNN_NPU_CORE_0_1_2) failed: " << ret << "\n";
    }

    rknn_sdk_version sdk_ver;
    if (rknn_query(ctx_, RKNN_QUERY_SDK_VERSION, &sdk_ver, sizeof(sdk_ver)) == RKNN_SUCC)
        std::cout << "RKNN API: " << sdk_ver.api_version << "  Driver: " << sdk_ver.drv_version << "\n" << std::flush;

    rknn_input_output_num io_num{};
    ret = rknn_query(ctx_, RKNN_QUERY_IN_OUT_NUM, &io_num, sizeof(io_num));
    if (ret != RKNN_SUCC || io_num.n_input != 1) {
        std::cerr << "RKNN_QUERY_IN_OUT_NUM failed or input count is not 1\n";
        return false;
    }
    n_output_ = io_num.n_output;

    rknn_tensor_attr input_attr{};
    input_attr.index = 0;
    ret = rknn_query(ctx_, RKNN_QUERY_INPUT_ATTR, &input_attr, sizeof(input_attr));
    if (ret != RKNN_SUCC || input_attr.n_dims != 4 ||
        input_attr.fmt != RKNN_TENSOR_NHWC) {
        std::cerr << "Invalid model input tensor\n";
        return false;
    }
    model_height_ = static_cast<int>(input_attr.dims[1]);
    model_width_ = static_cast<int>(input_attr.dims[2]);
    if (model_width_ != 640 || model_height_ != 640) {
        std::cerr << "Unsupported model input size: " << model_width_
                  << "x" << model_height_ << " (expected 640x640)\n";
        return false;
    }

    output_attrs_.resize(n_output_);
    for (int i = 0; i < n_output_; i++) {
        auto& attr = output_attrs_[i];
        memset(&attr, 0, sizeof(attr));
        attr.index = i;
        ret = rknn_query(ctx_, RKNN_QUERY_OUTPUT_ATTR, &attr, sizeof(attr));
        if (ret != RKNN_SUCC) {
            std::cerr << "RKNN_QUERY_OUTPUT_ATTR failed for output " << i << "\n";
            return false;
        }
    }

    if (cfg_.output_layout == "decoded") {
        if (n_output_ != 2) {
            std::cerr << "decoded layout requires 2 outputs, got " << n_output_ << "\n";
            return false;
        }
        for (int i = 0; i < n_output_; ++i) {
            const auto& attr = output_attrs_[i];
            if (attr.n_elems == 4 * 8400) box_output_idx_ = i;
            else if (attr.n_elems == 80 * 8400) cls_output_idx_ = i;
        }
        if (box_output_idx_ < 0 || cls_output_idx_ < 0) {
            std::cerr << "decoded layout box/class outputs not found\n";
            return false;
        }
        std::cout << "Model output layout=decoded box=" << box_output_idx_
                  << " cls=" << cls_output_idx_ << "\n" << std::flush;
    } else {
        std::string validation_error;
        if (!rockchip_postprocess_->validate(
                output_attrs_, model_width_, model_height_, &validation_error)) {
            std::cerr << "Invalid rockchip_dfl outputs: " << validation_error << "\n";
            return false;
        }
        std::cout << "Model output layout=rockchip_dfl outputs=" << n_output_
                  << "\n" << std::flush;
    }

    // ── Zero-copy 输入设置 ──────────────────────────────────────────────
    uint32_t inp_size = input_attr.size_with_stride > 0 ? input_attr.size_with_stride : input_attr.size;
    input_mem_ = rknn_create_mem(ctx_, inp_size);  // 预分配 NPU DMA 内存，后续 RGA/CPU 预处理结果直接写入这块内存，避免再从临时 input_buf memcpy 一次。
    if (!input_mem_) { std::cerr << "rknn_create_mem(input) failed\n"; return false; }

    // pass_through=0 → 交给SDK内部做格式/类型转换；我们这边送的是 UINT8 NHWC 格式
    input_attr.pass_through = 0;
    input_attr.type = RKNN_TENSOR_UINT8;
    input_attr.fmt  = RKNN_TENSOR_NHWC;
    ret = rknn_set_io_mem(ctx_, input_mem_, &input_attr);
    if (ret != RKNN_SUCC) { std::cerr << "rknn_set_io_mem(input) failed: " << ret << "\n"; return false; }
    std::cout << "Zero-copy input bound. size=" << inp_size << "\n" << std::flush;

    // 输出端：推理时用标准的 rknn_outputs_get(want_float=1) 即可（交给driver内部做反量化），
    // 所以这里不需要像输入那样额外绑定 zero-copy 输出。

    std::cout << "Model loaded. Inputs: " << io_num.n_input
              << "  Outputs: " << n_output_ << "\n" << std::flush;
    return true;
}

// DMA-BUF NV12 → RGB888，同时缩放到模型输入尺寸。
// 失败时目标内容不可用，调用方必须跳过本帧推理。
static bool rga_yuv_to_rgb_resize(const Frame& frame,
                                  uint8_t* dst, int dw, int dh) {
    rga_buffer_t src_buf = wrapbuffer_fd(
        frame.buffer_fd(), frame.width, frame.height, RK_FORMAT_YCbCr_420_SP,
        frame.dma_stride > 0 ? frame.dma_stride : frame.width, frame.height);
    rga_buffer_t dst_buf = wrapbuffer_virtualaddr(dst, dw, dh, RK_FORMAT_RGB_888);
    rga_buffer_t pat_buf{};

    im_rect srect{0, 0, frame.width, frame.height};
    im_rect drect{0, 0, dw, dh};
    im_rect prect{0, 0, 0, 0};

    IM_STATUS ret = improcess(src_buf, dst_buf, pat_buf, srect, drect, prect, 0);
    if (ret <= 0) {
        std::cerr << "[Infer] RGA improcess failed: " << imStrError(ret)
                   << " (" << ret << ")\n" << std::flush;
        return false;
    }
    return true;
}

struct LetterboxGeometry {
    int width;
    int height;
    int left;
    int top;
};

static LetterboxGeometry letterbox_geometry(int sw, int sh, int dw, int dh) {
    float scale = std::min(static_cast<float>(dw) / sw,
                           static_cast<float>(dh) / sh);
    // 计算等比例缩放区域，供 RGA letterbox 使用。
    int width = std::max(2, static_cast<int>(std::round(sw * scale)) & ~1);
    int height = std::max(2, static_cast<int>(std::round(sh * scale)) & ~1);
    return {width, height, (dw - width) / 2, (dh - height) / 2};
}

// DMA-BUF NV12 → RGB888 + letterbox，保留目标画布的 114 灰边填充。
static bool rga_yuv_to_rgb_letterbox(const Frame& frame,
                                    uint8_t* dst, int dw, int dh) {
    const auto box = letterbox_geometry(frame.width, frame.height, dw, dh);
    std::fill(dst, dst + static_cast<size_t>(dw) * dh * 3, 114);
    rga_buffer_t src_buf = wrapbuffer_fd(
        frame.buffer_fd(), frame.width, frame.height, RK_FORMAT_YCbCr_420_SP,
        frame.dma_stride > 0 ? frame.dma_stride : frame.width, frame.height);
    rga_buffer_t dst_buf = wrapbuffer_virtualaddr(dst, dw, dh, RK_FORMAT_RGB_888);
    rga_buffer_t pat_buf{};
    im_rect srect{0, 0, frame.width, frame.height};
    im_rect drect{box.left, box.top, box.width, box.height};
    im_rect prect{0, 0, 0, 0};
    IM_STATUS ret = improcess(src_buf, dst_buf, pat_buf, srect, drect, prect, 0);
    if (ret <= 0) {
        std::cerr << "[Infer] RGA letterbox failed: " << imStrError(ret)
                  << " (" << ret << ")\n" << std::flush;
        return false;
    }
    return true;
}

static json summarize_objects(const std::vector<Detection>& dets) {
    std::map<std::string, std::pair<int, float>> tally;
    for (const auto& d : dets) {
        auto& entry = tally[d.label];
        entry.first++;
        entry.second = std::max(entry.second, d.score);
    }
    json objects = json::array();
    for (const auto& [label, cv] : tally) {
        objects.push_back({
            {"label", label},
            {"count", cv.first},
            {"score", std::round(cv.second * 100.0f) / 100.0f}
        });
    }
    return objects;
}

// 把一帧的检测结果聚合成 MQTT 上报用的摘要：按 label 分组，统计每类出现次数和
// 该类里的最高置信度，输出形如 {"timestamp":..,"objects":[{"label","count","score"},...]}
// 的 JSON 字符串。这里只做聚合不做节流/去重，节流（report_interval_sec）和
// 去重（跟 summary_key() 比较）是 run() 调用它之后才做的事。
std::string InferThread::summarize(const std::vector<Detection>& dets) {
    json msg;
    msg["channel_id"] = cfg_.channel_id;
    msg["timestamp"] = static_cast<int64_t>(std::time(nullptr));
    msg["objects"]   = summarize_objects(dets);
    return msg.dump();
}

// 生成不含 timestamp 的内容签名，避免仅因上报时间变化而重复推送 MQTT。
std::string InferThread::summary_key(const std::vector<Detection>& dets) {
    return summarize_objects(dets).dump();
}

// 推理线程主循环，start() 起的线程跑的就是这个函数，running_ 为 false 时退出。
// 每轮流程：
//   1) 从 in_queue_ 阻塞取一帧（200ms超时，超时则continue重新检查running_），
//      再非阻塞排空队列里积压的旧帧，保证用的是最新一帧、不会越攒越多。
//   2) 按 infer_every_n_frames 跳帧：不是该推理的帧只往下走第4步的MQTT节流逻辑，
//      不做NPU推理（省算力，沿用上一次的 last_detections 上报）。
//   3) 真正推理的帧：RGA 将 NV12 DMA-BUF 转 RGB888 并缩放，失败则丢弃当前帧。
//      RGA 直接写入 RKNN 输入内存，rknn_run()跑NPU，按配置获取双路浮点输出或九路
//      raw INT8输出并解码成Detection列表，写入shared_dets_供EncodeThread叠框，
//      并打印各阶段耗时方便定位瓶颈。
//   4) MQTT上报：按 report_interval_sec 节流，且内容签名相同时不重复推送。
void InferThread::run() {
    //step 就是"每隔多少帧做一次真正的 NPU 推理"，用来给推理降频。
    const int step = std::max(1, cfg_.infer_every_n_frames);
    // 预处理目标直接使用 RKNN 输入 DMA 内存，避免每帧再复制约 1.2MB。
    auto* input_buf = static_cast<uint8_t*>(input_mem_->virt_addr);
    std::vector<Detection> last_detections;
    int frame_idx = 0;


    while (running_) {
        Frame frame;
        if (!in_queue_.pop(frame, 200)) continue;

        // 丢弃队列中积压的旧帧，始终对最新帧推理
        {
            Frame fresher;
            while (in_queue_.pop(fresher, 0)) frame = std::move(fresher);
        }

        if (frame_idx % step == 0) {
            using clk = std::chrono::steady_clock;
            auto t0 = clk::now();

            // 当前上游只传 NV12 DMA-BUF；不再兼容普通内存输入。
            if (frame.buffer_fd() < 0 || frame.pixel_format != PixelFormat::NV12) {
                std::cerr << "[Infer] expected NV12 DMA-BUF input, frame_id=" << frame.frame_id << "\n";
                ++frame_idx;
                continue;
            }
            const bool use_letterbox = cfg_.output_layout == "rockchip_dfl";
            const bool rga_ok = use_letterbox
                ? rga_yuv_to_rgb_letterbox(frame, input_buf, model_width_, model_height_)
                : rga_yuv_to_rgb_resize(frame, input_buf, model_width_, model_height_);
            if (!rga_ok) {
                std::cerr << "[Infer] RGA preprocessing failed, skipping frame_id=" << frame.frame_id << "\n";
                ++frame_idx;
                continue;
            }
            auto t1 = clk::now();

            // RGA 已经直接写入 RKNN 输入内存；同步 cache 后再启动 NPU。
            // rknn_set_io_mem 文档要求用户在 rknn_run 前保证输入 cache 一致。
            const int sync_ret = rknn_mem_sync(ctx_, input_mem_, RKNN_MEMORY_SYNC_TO_DEVICE);
            if (sync_ret != RKNN_SUCC) {
                std::cerr << "[Infer] rknn_mem_sync(input) failed: " << sync_ret << "\n";
            }
            auto t2 = clk::now();

            int run_ret = rknn_run(ctx_, nullptr);
            auto t3 = clk::now();

            if (run_ret == RKNN_SUCC) {
                std::vector<rknn_output> outputs(static_cast<size_t>(n_output_));
                for (int i = 0; i < n_output_; ++i) {
                    outputs[i].index = i;
                    outputs[i].want_float = cfg_.output_layout == "decoded";
                    outputs[i].is_prealloc = 0;
                }
                int get_ret =
                    rknn_outputs_get(ctx_, n_output_, outputs.data(), nullptr);
                if (get_ret == RKNN_SUCC) {
                    if (cfg_.output_layout == "decoded") {
                        constexpr int N_ANCHORS = 8400;
                        const float* box = static_cast<const float*>(
                            outputs[box_output_idx_].buf);
                        const float* cls = static_cast<const float*>(
                            outputs[cls_output_idx_].buf);
                        last_detections = decoded_postprocess_->process(
                            box, cls, N_ANCHORS, frame.width, frame.height);
                    } else {
                        last_detections = rockchip_postprocess_->process(
                            outputs, output_attrs_, model_width_, model_height_,
                            frame.width, frame.height);
                    }
                    int release_ret =
                        rknn_outputs_release(ctx_, n_output_, outputs.data());
                    if (release_ret != RKNN_SUCC)
                        std::cerr << "[Infer] rknn_outputs_release failed: "
                                  << release_ret << "\n";
                } else {
                    std::cerr << "[Infer] rknn_outputs_get failed: "
                              << get_ret << "\n";
                }
            } else {
                std::cerr << "[Infer] rknn_run failed: " << run_ret << "\n";
            }
            auto t4 = clk::now();

            auto ms = [](auto a, auto b){ return std::chrono::duration<float,std::milli>(b-a).count(); };
            std::cout << "[Infer] channel=" << cfg_.channel_id
                      << " preprocess:" << ms(t0,t1) << " cpy:" << ms(t1,t2)
                      << " npu:" << ms(t2,t3) << " cnv:" << ms(t3,t4)
                      << " total:" << ms(t0,t4) << " ms objs:" << last_detections.size() << "\n" << std::flush;

            shared_dets_.update(last_detections, frame.frame_id, frame.pts_ms,
                                frame.width, frame.height);
            if (cfg_.track_debug_logging && frame_idx % 30 == 0) {
                size_t matched = 0, created = 0, lost = 0;
                shared_dets_.get_debug_stats(matched, created, lost);
                const uint64_t reversal_damped = shared_dets_.get_reversal_damped_total();
                std::cout << "[TrackStats] channel=" << cfg_.channel_id
                          << " infer_frame=" << frame.frame_id
                          << " infer_pts_ms=" << frame.pts_ms
                          << " infer_queue=" << in_queue_.size()
                          << " matched=" << matched << " created=" << created
                          << " lost=" << lost
                          << " reversal_damped_total=" << reversal_damped
                          << "\n" << std::flush;
            }
        }
        frame_idx++;

        // MQTT 上报
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(
                now - last_report_time_).count() >= det_cfg_.report_interval_sec) {
            last_report_time_ = now;
            std::string key = summary_key(last_detections);
            if (key != last_summary_key_) {
                last_summary_key_ = key;
                mqtt_queue_.push({cfg_.channel_id, mqtt_topic_, summarize(last_detections)}, 100);
            }
        }
    }
}
