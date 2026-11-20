#pragma once
#include <string>
#include <functional>
#include <thread>
#include <atomic>
#include "common/BlockingQueue.hpp"
#include "common/Frame.hpp"
#include "common/FrameBufferPool.hpp"
#include "capture/IVideoSource.hpp"

// 拉流配置，从 config.json 读取后传入 PullStreamThread
struct PullStreamConfig {
    std::string channel_id = "single";
    std::string url;          // RTSP/RTMP/HTTP-FLV 拉流地址，如 rtmp://127.0.0.1/live/desk
    int width;                // 期望分辨率宽（像素）
    int height;               // 期望分辨率高（像素）
    // 解码后的处理/输出分辨率。为 0 时保持解码分辨率；拉 4K 时可设为 1920x1080。
    int output_width = 0;
    int output_height = 0;
    int fps;                  // 期望帧率
    int reconnect_sec = 5;    // 断线重连等待秒数，默认 5 秒
};

// PullStreamThread：实现 IVideoSource 接口的拉流线程。
//
// 使用 FFmpeg 从 SRS 等服务器拉取 H.264/H.265 码流，通过 Rockchip MPP 硬解码为图像，
// 然后通过 RGA 缩放或直接复用 NV12 DMA buffer 后填入队列，驱动下游 ChannelInference 与 EncodeThread。
//
// 编码队列投递最多等待 100ms；推理通过回调提交，接收方保留最新帧。
class PullStreamThread : public IVideoSource {
public:
    PullStreamThread(const PullStreamConfig& cfg,
                     BlockingQueue<Frame>& enc_queue,
                     std::function<bool(Frame)> submit_inference,
                     std::shared_ptr<FrameBufferPool> frame_pool);
    ~PullStreamThread();

    // 启动拉流工作线程
    void start() override;
    // 停止拉流并等待工作线程 join 退出，释放 FFmpeg 资源
    void stop() override;

private:
    static int interrupt_callback(void* opaque);
    std::string log_tag() const;
    void run();          // 工作线程主循环

    PullStreamConfig        cfg_;
    BlockingQueue<Frame>&   enc_queue_;    // 投递给 EncodeThread
    std::function<bool(Frame)> submit_inference_;  // 在视频输入线程中提交帧。
    std::shared_ptr<FrameBufferPool> frame_pool_;
    MppBufferGroup output_buffer_group_ = nullptr;
    std::thread             thread_;
    std::atomic<bool>       running_{false};
};
