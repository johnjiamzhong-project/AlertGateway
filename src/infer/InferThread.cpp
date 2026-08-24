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

namespace {

constexpr const char* kYolo11ClassNames[] = {
    "cell phone", "cup", "keyboard", "mouse", "laptop", "book"
};

bool is_decoded_layout(const std::string& layout) {
    return layout == "decoded" || layout == "yolo11_decoded";
}

bool is_yolo11_decoded_layout(const std::string& layout) {
    return layout == "yolo11_decoded";
}

bool uses_letterbox(const std::string& layout) {
    return layout == "rockchip_dfl" || layout == "yolo11_decoded";
}

}  // namespace

static std::string encode_base64(const std::vector<uint8_t>& bytes) {
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i=0; i<bytes.size(); i+=3) {
        uint32_t v=bytes[i]<<16;
        if(i+1<bytes.size()) v|=bytes[i+1]<<8;
        if(i+2<bytes.size()) v|=bytes[i+2];
        out += table[(v>>18)&63]; out += table[(v>>12)&63];
        out += i+1<bytes.size()?table[(v>>6)&63]:'=';
        out += i+2<bytes.size()?table[v&63]:'=';
    }
    return out;
}

// 只保存引用/配置，不做任何 RKNN 或线程相关的初始化——真正的初始化都推迟到 start()，
// 这样构造对象本身不会失败，失败（模型加载不了等）统一在 start() 里抛异常处理。
InferThread::InferThread(const ModelConfig& model_cfg,
                         const DetectionConfig& det_cfg,
                         const ImageProcessingConfig& image_cfg,
                         BlockingQueue<Frame>& in_queue,
                         BlockingQueue<std::string>& mqtt_queue,
                         SharedDetections& shared_dets,
                         NpuInferenceSchedulerPtr npu_scheduler)
    : cfg_(model_cfg), det_cfg_(det_cfg),
      image_cfg_(image_cfg),
      in_queue_(in_queue), mqtt_queue_(mqtt_queue), shared_dets_(shared_dets),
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
            {cfg_.channel_id, cfg_.target_infer_fps, cfg_.npu_weight, cfg_.schedule_phase_ms},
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
    if (is_yolo11_decoded_layout(cfg_.output_layout)) {
        yolo_cfg.class_names = {
            kYolo11ClassNames[0], kYolo11ClassNames[1], kYolo11ClassNames[2],
            kYolo11ClassNames[3], kYolo11ClassNames[4], kYolo11ClassNames[5]
        };
        yolo_cfg.use_letterbox = true;
        decoded_postprocess_ = std::make_unique<YoloPostprocess>(yolo_cfg);
    } else if (cfg_.output_layout == "decoded") {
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
              << " scheduler cpu:" << result.preprocess_ms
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
        mqtt_queue_.push(summarize(result.detections, nullptr, nullptr), 100);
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

    if (is_decoded_layout(cfg_.output_layout)) {
        if (n_output_ != 2) {
            std::cerr << cfg_.output_layout << " layout requires 2 outputs, got "
                      << n_output_ << "\n";
            return false;
        }
        const int class_count = is_yolo11_decoded_layout(cfg_.output_layout) ? 6 : 80;
        for (int i = 0; i < n_output_; ++i) {
            const auto& attr = output_attrs_[i];
            if (attr.n_elems == 4 * 8400) box_output_idx_ = i;
            else if (attr.n_elems == class_count * 8400) cls_output_idx_ = i;
        }
        if (box_output_idx_ < 0 || cls_output_idx_ < 0) {
            std::cerr << cfg_.output_layout << " layout box/class outputs not found\n";
            return false;
        }
        std::cout << "Model output layout=" << cfg_.output_layout
                  << " box=" << box_output_idx_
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
    input_mem_ = rknn_create_mem(ctx_, inp_size);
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

class MppReadGuard {
public:
    explicit MppReadGuard(const Frame& frame) : frame_(frame) {
        if (frame_.dma_buffer && frame_.dma_buffer->buffer) {
            mpp_buffer_sync_ro_begin(frame_.dma_buffer->buffer);
            synced_ = true;
        }
    }

    ~MppReadGuard() {
        if (synced_) mpp_buffer_sync_ro_end(frame_.dma_buffer->buffer);
    }

private:
    const Frame& frame_;
    bool synced_ = false;
};

// CPU 路径：NV12 (4:2:0 Semi-Planar) → RGB888 颜色空间转换，按 BT.601 标准公式。
// 仅作为 RGA 硬件转换失败时的兜底；支持普通连续内存和 MPP DMA-BUF 映射。
static void nv12_to_rgb(const Frame& frame, uint8_t* rgb, int width, int height) {
    MppReadGuard read_guard(frame);
    const uint8_t* nv12 = frame.data();
    if (!nv12) return;
    const int stride = frame.dma_stride > 0 ? frame.dma_stride : frame.width;
    auto clamp = [](int v) -> uint8_t {
        return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
    };
    const uint8_t* y_plane = nv12;
    const uint8_t* uv_plane = nv12 + stride * height;
    for (int i = 0; i < height; i++) {
        for (int j = 0; j < width; j++) {
            int y = y_plane[i * stride + j];
            int uv_idx = (i / 2) * stride + (j & ~1);
            int u = uv_plane[uv_idx];
            int v = uv_plane[uv_idx + 1];

            int c = y - 16;
            int d = u - 128;
            int e = v - 128;

            int rgb_idx = (i * width + j) * 3;
            rgb[rgb_idx + 0] = clamp((298 * c + 409 * e + 128) >> 8);
            rgb[rgb_idx + 1] = clamp((298 * c - 100 * d - 208 * e + 128) >> 8);
            rgb[rgb_idx + 2] = clamp((298 * c + 516 * d + 128) >> 8);
        }
    }
}

// CPU 路径：YUYV422 → RGB888 颜色空间转换，按 BT.601 标准公式逐像素计算。
// 只在 RGA 硬件转换失败时作为兜底调用（见 rga_yuyv_to_rgb_resize 的返回值检查），
// 正常情况下不会走这里，纯CPU计算比RGA慢很多。
// YUYV422 每2个像素共享一组 U/V，所以内层循环 j 每次步进2，一次处理一对像素(y0,y1)。
static void yuyv_to_rgb(const Frame& frame, uint8_t* rgb, int width, int height) {
    MppReadGuard read_guard(frame);
    const uint8_t* yuyv = frame.data();
    if (!yuyv) return;
    const int stride = frame.dma_stride > 0 ? frame.dma_stride : frame.width * 2;
    auto clamp = [](int v) -> uint8_t {
        return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
    };
    for (int i = 0; i < height; i++) {
        for (int j = 0; j < width; j += 2) {
            int base = i * stride + j * 2;
            int y0 = yuyv[base],   u = yuyv[base+1];
            int y1 = yuyv[base+2], v = yuyv[base+3];
            int c0 = y0-16, c1 = y1-16, d = u-128, e = v-128;
            int out = (i * width + j) * 3;
            rgb[out+0] = clamp((298*c0 + 409*e + 128) >> 8);
            rgb[out+1] = clamp((298*c0 - 100*d - 208*e + 128) >> 8);
            rgb[out+2] = clamp((298*c0 + 516*d + 128) >> 8);
            rgb[out+3] = clamp((298*c1 + 409*e + 128) >> 8);
            rgb[out+4] = clamp((298*c1 - 100*d - 208*e + 128) >> 8);
            rgb[out+5] = clamp((298*c1 + 516*d + 128) >> 8);
        }
    }
}

// CPU 路径：把 RGB888 图像最近邻缩放到目标尺寸(dw×dh)，配合上面 yuyv_to_rgb 一起
// 作为 RGA 硬件失败时的兜底（RGA 是硬件一次完成转换+缩放，这里CPU分两步做）。
// 目标像素(dx,dy)按比例反算回源图坐标(sx,sy)，直接取最近的源像素，不做插值。
static void resize_rgb(const uint8_t* src, int sw, int sh,
                        uint8_t* dst, int dw, int dh) {
    for (int dy = 0; dy < dh; dy++) {
        int sy = dy * sh / dh;
        for (int dx = 0; dx < dw; dx++) {
            int sx = dx * sw / dw;
            const uint8_t* s = src + (sy * sw + sx) * 3;
            uint8_t*       d = dst + (dy * dw + dx) * 3;
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
        }
    }
}

// RGA 硬件一次完成 YUYV422 -> RGB888 + 缩放（整图拉伸，不做 letterbox）。
// 返回 false 时 dst 内容不可信，调用方应回退到 CPU 路径。
// RGA 硬件一次完成 YUV (YUYV 或 NV12) -> RGB888 + 缩放（整图拉伸，不做 letterbox）。
// 返回 false 时 dst 内容不可信，调用方应回退到 CPU 路径。
static bool rga_yuv_to_rgb_resize(const Frame& frame, const TileRect* region,
                                   uint8_t* dst, int dw, int dh) {
    const int sw = frame.width;
    const int sh = frame.height;
    const PixelFormat fmt = frame.pixel_format;
    const uint8_t* src = frame.data();
    if (!src && frame.buffer_fd() < 0) return false;
    int rga_fmt = (fmt == PixelFormat::NV12) ? RK_FORMAT_YCbCr_420_SP : RK_FORMAT_YUYV_422;
    rga_buffer_t src_buf = frame.buffer_fd() >= 0
        ? wrapbuffer_fd(frame.buffer_fd(), sw, sh, rga_fmt,
                        frame.dma_stride > 0 ? frame.dma_stride : sw, sh)
        : wrapbuffer_virtualaddr(const_cast<uint8_t*>(src), sw, sh, rga_fmt);
    rga_buffer_t dst_buf = wrapbuffer_virtualaddr(dst, dw, dh, RK_FORMAT_RGB_888);
    rga_buffer_t pat_buf{};

    const TileRect full{0, 0, sw, sh};
    const TileRect& source = region ? *region : full;
    im_rect srect{source.x, source.y, source.width, source.height};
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
    // RGA RGB 目标矩形要求偶数起点和尺寸；CPU 回退和后处理共用此几何，
    // 因而对动态联合 ROI 的坐标回映仍保持一致。
    int width = std::max(2, static_cast<int>(std::round(sw * scale)) & ~1);
    int height = std::max(2, static_cast<int>(std::round(sh * scale)) & ~1);
    return {width, height, (dw - width) / 2, (dh - height) / 2};
}

static void resize_rgb_letterbox(const uint8_t* src, int sw, int sh,
                                 uint8_t* dst, int dw, int dh) {
    const auto box = letterbox_geometry(sw, sh, dw, dh);
    std::fill(dst, dst + static_cast<size_t>(dw) * dh * 3, 114);
    for (int dy = 0; dy < box.height; ++dy) {
        int sy = dy * sh / box.height;
        for (int dx = 0; dx < box.width; ++dx) {
            int sx = dx * sw / box.width;
            const uint8_t* source = src + (sy * sw + sx) * 3;
            uint8_t* target = dst + ((box.top + dy) * dw + box.left + dx) * 3;
            target[0] = source[0];
            target[1] = source[1];
            target[2] = source[2];
        }
    }
}

// RGA 硬件一次完成 YUV (YUYV 或 NV12) -> RGB888 + 缩放并补 114 灰边（Letterbox）。
// 返回 false 时 dst 内容不可信，调用方应回退到 CPU 路径。
static bool rga_yuv_to_rgb_letterbox(const Frame& frame, const TileRect* region,
                                     uint8_t* dst, int dw, int dh) {
    const int sw = frame.width;
    const int sh = frame.height;
    const PixelFormat fmt = frame.pixel_format;
    const uint8_t* src = frame.data();
    if (!src && frame.buffer_fd() < 0) return false;
    const TileRect full{0, 0, sw, sh};
    const TileRect& source = region ? *region : full;
    const auto box = letterbox_geometry(source.width, source.height, dw, dh);
    std::fill(dst, dst + static_cast<size_t>(dw) * dh * 3, 114);
    int rga_fmt = (fmt == PixelFormat::NV12) ? RK_FORMAT_YCbCr_420_SP : RK_FORMAT_YUYV_422;
    rga_buffer_t src_buf = frame.buffer_fd() >= 0
        ? wrapbuffer_fd(frame.buffer_fd(), sw, sh, rga_fmt,
                        frame.dma_stride > 0 ? frame.dma_stride : sw, sh)
        : wrapbuffer_virtualaddr(const_cast<uint8_t*>(src), sw, sh, rga_fmt);
    rga_buffer_t dst_buf = wrapbuffer_virtualaddr(dst, dw, dh, RK_FORMAT_RGB_888);
    rga_buffer_t pat_buf{};
    im_rect srect{source.x, source.y, source.width, source.height};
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
std::string InferThread::summarize(const std::vector<Detection>& dets, const Thumbnail* thumbnail, const std::vector<RoiEvent>* events) {
    json msg;
    msg["channel_id"] = cfg_.channel_id;
    msg["timestamp"] = static_cast<int64_t>(std::time(nullptr));
    msg["objects"]   = summarize_objects(dets);
    if (thumbnail && !thumbnail->data.empty()) {
        msg["thumbnail"] = {{"width", thumbnail->width}, {"height", thumbnail->height},
                             {"format", thumbnail->format}, {"data", encode_base64(thumbnail->data)}};
    }
    if (events && !events->empty()) {
        msg["roi_events"] = json::array();
        for (const auto& e : *events)
            msg["roi_events"].push_back({{"region", e.region_id}, {"label", e.label}, {"dwell_sec", e.dwell_sec}});
    }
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
//   3) 真正推理的帧：YUYV422→RGB888+缩放到模型输入尺寸（优先走RGA硬件，失败回退CPU），
//      memcpy进zero-copy输入buf，rknn_run()跑NPU，按配置获取双路浮点输出或九路
//      raw INT8输出并解码成Detection列表，写入shared_dets_供EncodeThread叠框，
//      并打印各阶段耗时方便定位瓶颈。
//   4) MQTT上报：按 report_interval_sec 节流，且内容签名相同时不重复推送。
void InferThread::run() {
    //step 就是"每隔多少帧做一次真正的 NPU 推理"，用来给推理降频。
    const int step = std::max(1, cfg_.infer_every_n_frames);
    std::vector<uint8_t> rgb_buf;
    // 预处理目标直接使用 RKNN 输入 DMA 内存，避免每帧再复制约 1.2MB。
    auto* input_buf = static_cast<uint8_t*>(input_mem_->virt_addr);
    std::vector<Detection> last_detections;
    int frame_idx = 0;
    int rga_fail_count = 0;
    RoiFilter roi_filter(image_cfg_.roi);
    TilingTask tiling_task(image_cfg_.tiling);
    ThumbnailTask thumbnail_task(image_cfg_.thumbnail);
    Thumbnail pending_thumbnail;
    bool has_thumbnail = false;
    std::vector<RoiEvent> pending_events;
    uint64_t completed_frames = 0;
    uint64_t inference_frames = 0;
    uint64_t loop_us = 0;
    uint64_t inference_us = 0;
    uint64_t pop_wait_us = 0;
    auto infer_stats_t = std::chrono::steady_clock::now();


    while (running_) {
        const auto loop_started = std::chrono::steady_clock::now();
        Frame frame;
        if (!in_queue_.pop(frame, 200)) continue;
        pop_wait_us += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - loop_started).count());

        // 丢弃队列中积压的旧帧，始终对最新帧推理
        {
            Frame fresher;
            while (in_queue_.pop(fresher, 0)) frame = std::move(fresher);
        }

        const auto inference_started = std::chrono::steady_clock::now();
        if (frame_idx % step == 0) {
            has_thumbnail = false;
            pending_events.clear();
            bool done_tiling = false;
            if (image_cfg_.tiling.enabled && image_cfg_.roi.enabled) {
                auto clamp01 = [](float v) { return std::max(0.0f, std::min(1.0f, v)); };
                std::vector<RoiRect> temp_regions;
                for (const auto& r : image_cfg_.roi.regions) {
                    float x = clamp01(r.x), y = clamp01(r.y), x2 = clamp01(r.x + r.w), y2 = clamp01(r.y + r.h);
                    if (x2 > x && y2 > y) {
                        temp_regions.push_back({x * frame.width, y * frame.height, x2 * frame.width, y2 * frame.height});
                    }
                }
                if (!temp_regions.empty()) {
                    auto tiles = tiling_task.make_tiles(frame.width, frame.height, temp_regions.front());
                    if (!tiles.empty()) {
                        std::cout << "[Infer] Running ROI Tiling with " << tiles.size() << " tiles.\n" << std::flush;
                        std::vector<TiledDetection> tiled_detections;
                        for (const auto& tile : tiles) {
                            auto tile_detections = infer_once(frame, &tile);
                            for (auto& d : tile_detections) {
                                d.x1 += tile.x; d.x2 += tile.x;
                                d.y1 += tile.y; d.y2 += tile.y;
                                tiled_detections.push_back({std::move(d), tile});
                            }
                        }
                        const auto joint_recheck_regions = tiling_task.make_joint_recheck_regions(
                            tiled_detections, frame.width, frame.height);
                        auto roi_candidates = tiling_task.merge_boundary_detections(std::move(tiled_detections));
                        if (tiling_task.last_boundary_merge_count() > 0) {
                            std::cout << "[Infer] ROI boundary merges="
                                      << tiling_task.last_boundary_merge_count() << "\n" << std::flush;
                        }
                        if (!joint_recheck_regions.empty()) {
                            std::cout << "[Infer] ROI overlap candidates=" << joint_recheck_regions.size()
                                      << ", running joint-ROI recheck.\n"
                                      << std::flush;
                            // 复检 ROI 由跨缝候选对联合生成；完整框会在进入 Tracker 前
                            // 替换 tile 半框，避免同一物体建立两条轨迹。
                            std::vector<TiledDetection> joint_detections;
                            for (const TileRect& joint_roi : joint_recheck_regions) {
                                auto rechecked = infer_once(frame, &joint_roi);
                                for (auto& d : rechecked) {
                                    d.x1 += joint_roi.x; d.x2 += joint_roi.x;
                                    d.y1 += joint_roi.y; d.y2 += joint_roi.y;
                                }
                                for (auto& d : rechecked) {
                                    joint_detections.push_back({std::move(d), joint_roi,
                                        TiledDetection::Origin::JointRecheck});
                                }
                            }
                            const size_t suppressed =
                                tiling_task.suppress_tile_duplicates(roi_candidates,
                                                                     joint_detections);
                            if (suppressed > 0) {
                                std::cout << "[Infer] joint-ROI suppressed tile duplicates="
                                          << suppressed << "\n" << std::flush;
                            }
                            roi_candidates.insert(roi_candidates.end(),
                                                   joint_detections.begin(),
                                                   joint_detections.end());
                        }
                        roi_candidates = tiling_task.select_exclusive_candidates(std::move(roi_candidates));
                        if (tiling_task.last_exclusive_suppression_count() > 0) {
                            std::cout << "[Infer] ROI exclusive suppression="
                                      << tiling_task.last_exclusive_suppression_count() << "\n" << std::flush;
                        }
                        last_detections = TilingTask::detections_only(std::move(roi_candidates));
                        last_detections = tiling_task.merge(std::move(last_detections));
                        if (tiling_task.last_cross_class_duplicate_count() > 0) {
                            std::cout << "[Infer] cross-class near-duplicate suppression="
                                      << tiling_task.last_cross_class_duplicate_count()
                                      << "\n" << std::flush;
                        }
                        // Apply ROI filter to track/dwell events and filter outliers
                        last_detections = roi_filter.filter(last_detections, frame.width, frame.height, frame.timestamp_ms, &pending_events);
                        done_tiling = true;
                    }
                }
            }

            if (!done_tiling) {
                using clk = std::chrono::steady_clock;
                auto t0 = clk::now();

                // YUYV/NV12 → RGB888 + 缩放，直接写入 RKNN 输入 DMA 内存。
                // RGA 硬件优先，失败时回退到 CPU 路径。
                bool use_letterbox = uses_letterbox(cfg_.output_layout);
                bool rga_ok = use_letterbox
                    ? rga_yuv_to_rgb_letterbox(frame, nullptr, input_buf, model_width_, model_height_)
                    : rga_yuv_to_rgb_resize(frame, nullptr, input_buf, model_width_, model_height_);
                if (!rga_ok) {
                    rgb_buf.resize(frame.width * frame.height * 3);
                    if (frame.pixel_format == PixelFormat::NV12) {
                        nv12_to_rgb(frame, rgb_buf.data(), frame.width, frame.height);
                    } else {
                        yuyv_to_rgb(frame, rgb_buf.data(), frame.width, frame.height);
                    }
                    if (use_letterbox)
                        resize_rgb_letterbox(rgb_buf.data(), frame.width, frame.height,
                                             input_buf, model_width_, model_height_);
                    else
                        resize_rgb(rgb_buf.data(), frame.width, frame.height,
                                   input_buf, model_width_, model_height_);
                    if (++rga_fail_count % 30 == 1) {
                        std::cerr << "[Infer] RGA path failed, using CPU fallback ("
                                  << rga_fail_count << " times)\n" << std::flush;
                    }
                }
                auto t1 = clk::now();

                // RGA/CPU 已经直接写入 RKNN 输入内存；同步 cache 后再启动 NPU。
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
                        outputs[i].want_float = is_decoded_layout(cfg_.output_layout);
                        outputs[i].is_prealloc = 0;
                    }
                    int get_ret =
                        rknn_outputs_get(ctx_, n_output_, outputs.data(), nullptr);
                    if (get_ret == RKNN_SUCC) {
                        if (is_decoded_layout(cfg_.output_layout)) {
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
                // 生产 start.sh 会把 stdout 追加到 /tmp/ag.log；不要在每次推理都格式化、
                // 刷写 5 个浮点耗时，否则日志 I/O 会直接挤占推理线程。每 30 个输入帧保留
                // 一条约 1 秒粒度的诊断记录，错误路径和启动日志继续按原逻辑及时 flush。
                if (frame_idx % 30 == 0) {
                    std::cout << "[Infer] channel=" << cfg_.channel_id
                              << " cpu:" << ms(t0,t1) << " cpy:" << ms(t1,t2)
                              << " npu:" << ms(t2,t3) << " cnv:" << ms(t3,t4)
                              << " total:" << ms(t0,t4) << " ms objs:" << last_detections.size()
                              << "\n" << std::flush;
                }

                // Apply ROI filter to filter outliers and track dwell times
                last_detections = roi_filter.filter(last_detections, frame.width, frame.height,
                                                    frame.timestamp_ms, &pending_events);
            }

            has_thumbnail = false;
            if (image_cfg_.thumbnail.enabled &&
                (!image_cfg_.thumbnail.on_detection_only || !last_detections.empty())) {
                pending_thumbnail = thumbnail_task.create(frame);
                has_thumbnail = true;
            }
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
        if (frame_idx % step == 0) {
            ++inference_frames;
            inference_us += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - inference_started).count());
        }
        frame_idx++;

        // MQTT 上报
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(
                now - last_report_time_).count() >= det_cfg_.report_interval_sec) {
            last_report_time_ = now;
            std::string key = summary_key(last_detections);
            if (key != last_summary_key_ || !pending_events.empty()) {
                last_summary_key_ = key;
                mqtt_queue_.push(summarize(last_detections, has_thumbnail ? &pending_thumbnail : nullptr, &pending_events), 100);
            }
        }

        ++completed_frames;
        const auto loop_finished = std::chrono::steady_clock::now();
        loop_us += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(loop_finished - loop_started).count());
        const double stats_elapsed = std::chrono::duration<double>(loop_finished - infer_stats_t).count();
        if (stats_elapsed >= 10.0) {
            std::cerr << "[InferStats] channel=" << cfg_.channel_id
                      << " frame_fps=" << (completed_frames / stats_elapsed)
                      << " infer_fps=" << (inference_frames / stats_elapsed)
                      << " avg_loop_ms=" << (completed_frames == 0 ? 0.0 : loop_us / 1000.0 / completed_frames)
                      << " avg_infer_ms=" << (inference_frames == 0 ? 0.0 : inference_us / 1000.0 / inference_frames)
                      << " avg_pop_wait_ms=" << (completed_frames == 0 ? 0.0 : pop_wait_us / 1000.0 / completed_frames)
                      << " frame_idx=" << frame_idx
                      << " queue=" << in_queue_.size()
                      << "\n" << std::flush;
            completed_frames = inference_frames = loop_us = inference_us = pop_wait_us = 0;
            infer_stats_t = loop_finished;
        }
    }
}

std::vector<Detection> InferThread::infer_once(const Frame& frame, const TileRect* region) {
    // ROI Tiling 与普通推理共用同一块 RKNN 输入 DMA 内存，避免临时输入缓冲区复制。
    auto* input = static_cast<uint8_t*>(input_mem_->virt_addr);
    bool letterbox = uses_letterbox(cfg_.output_layout);
    const int source_width = region ? region->width : frame.width;
    const int source_height = region ? region->height : frame.height;
    bool ok = letterbox
        ? rga_yuv_to_rgb_letterbox(frame, region, input, model_width_, model_height_)
        : rga_yuv_to_rgb_resize(frame, region, input, model_width_, model_height_);
    if (!ok) {
        if (region) {
            TilingTask tiling_task(TilingConfig{true, 1, 1, 0.0f, 0.45f});
            Frame tile_frame = tiling_task.crop(frame, *region);
            return infer_once(tile_frame, nullptr);
        }
        std::vector<uint8_t> rgb_buf(source_width * source_height * 3);
        if (frame.pixel_format == PixelFormat::NV12) {
            nv12_to_rgb(frame, rgb_buf.data(), source_width, source_height);
        } else {
            yuyv_to_rgb(frame, rgb_buf.data(), source_width, source_height);
        }
        if (letterbox) {
            resize_rgb_letterbox(rgb_buf.data(), source_width, source_height, input, model_width_, model_height_);
        } else {
            resize_rgb(rgb_buf.data(), source_width, source_height, input, model_width_, model_height_);
        }
    }
    const int sync_ret = rknn_mem_sync(ctx_, input_mem_, RKNN_MEMORY_SYNC_TO_DEVICE);
    if (sync_ret != RKNN_SUCC) return {};
    if (rknn_run(ctx_, nullptr) != RKNN_SUCC) return {};
    std::vector<rknn_output> outputs(static_cast<size_t>(n_output_));
    for (int i=0;i<n_output_;++i) { outputs[i].index=i; outputs[i].want_float=is_decoded_layout(cfg_.output_layout); outputs[i].is_prealloc=0; }
    std::vector<Detection> detections;
    if (rknn_outputs_get(ctx_,n_output_,outputs.data(),nullptr)==RKNN_SUCC) {
        if (is_decoded_layout(cfg_.output_layout)) {
            detections=decoded_postprocess_->process(static_cast<const float*>(outputs[box_output_idx_].buf),
                static_cast<const float*>(outputs[cls_output_idx_].buf),8400,source_width,source_height);
        } else detections=rockchip_postprocess_->process(outputs,output_attrs_,model_width_,model_height_,source_width,source_height);
        rknn_outputs_release(ctx_,n_output_,outputs.data());
    }
    return detections;
}
