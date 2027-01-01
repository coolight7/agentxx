/// 文档去扭曲模型的实现
#include "ocr_unwarp_model.h"

#include "ocr_image.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace agentxx_ggml::ocr {

namespace {

int clampByte(float value) {
    const int rounded = static_cast<int>(std::lround(value * 255.0f));
    return std::clamp(rounded, 0, 255);
}

} // namespace

bool UnwarpModel::load(
    const std::string& path,
    const std::string& device,
    int                threads,
    std::string&       error
) {
    if (path.empty()) {
        error = "unwarp model path is empty";
        return false;
    }
    if (!model_.load(path, device, threads, error)) {
        error = "cannot load unwarp model: " + error;
        return false;
    }
    loaded_ = true;
    return true;
}

bool UnwarpModel::loaded() const noexcept {
    return loaded_ && model_.loaded();
}

void UnwarpModel::unload() {
    model_.unload();
    loaded_ = false;
}

bool UnwarpModel::unwarp(const Image& image, int maxSide, Image& result, std::string& error) {
    result = {};
    if (!loaded()) {
        error = "unwarp model is not loaded";
        return false;
    }
    if (image.empty()) {
        error = "image is empty";
        return false;
    }

    // 大图先缩小：模型按输入尺寸推理，尺寸越大越慢，去扭曲本身不需要原始分辨率
    const int   limit   = std::clamp(maxSide, 320, 4096);
    const int   longest = std::max(image.width, image.height);
    const Image source  = longest > limit
                              ? resizeBilinear(
                                    image,
                                    std::max(1, image.width * limit / longest),
                                    std::max(1, image.height * limit / longest)
                                )
                              : image;
    const int width  = source.width;
    const int height = source.height;

    std::vector<float> input;
    // 与 PaddleX 的 Normalize(mean=0, std=1, scale=1/255) 一致：只缩放到 0..1
    toNchw(source, width, height, /*bgr=*/true, 1.0f / 255.0f, input);

    const Program& program = model_.program();
    if (program.inputs.empty()) {
        error = "unwarp model has no input";
        return false;
    }
    std::vector<GraphInput> inputs(1);
    inputs[0].name   = program.inputs.front().name;
    inputs[0].shape  = {1, 3, height, width};
    inputs[0].floats = std::move(input);

    std::vector<GraphOutput> outputs;
    if (!model_.run(inputs, outputs, error)) {
        return false;
    }
    if (outputs.empty() || outputs.front().floats.empty()) {
        error = "unwarp model returned no image";
        return false;
    }
    const auto& out = outputs.front();
    if (out.floats.size() < static_cast<size_t>(3) * width * height) {
        error = "unwarp model returned an unexpected output size";
        return false;
    }

    // 输出是 BGR 的 0..1 图片：还原成 0..255 并转回 RGB
    result.width  = width;
    result.height = height;
    result.rgb.resize(static_cast<size_t>(width) * height * 3);
    const size_t plane = static_cast<size_t>(width) * height;
    for (size_t i = 0; i < plane; ++i) {
        const float blue  = out.floats[i];
        const float green = out.floats[plane + i];
        const float red   = out.floats[2 * plane + i];
        result.rgb[i * 3]     = static_cast<uint8_t>(clampByte(red));
        result.rgb[i * 3 + 1] = static_cast<uint8_t>(clampByte(green));
        result.rgb[i * 3 + 2] = static_cast<uint8_t>(clampByte(blue));
    }
    return true;
}

} // namespace agentxx_ggml::ocr
