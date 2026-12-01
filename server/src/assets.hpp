#pragma once

#include <cstddef>
#include <string_view>

// 前端静态文件在构建期被嵌进二进制（server/tools/embed_assets.py 生成
// assets_embedded.cpp），所以部署时只需要拷一个可执行文件。
struct Asset {
    std::string_view path;         // 以 / 开头，例如 /index.html
    std::string_view contentType;  // 与 Go mime 表一致，含 charset
    std::string_view content;
};

extern const Asset kAssets[];
extern const size_t kAssetCount;

inline const Asset* findAsset(std::string_view path) {
    for (size_t i = 0; i < kAssetCount; ++i) {
        if (kAssets[i].path == path) return &kAssets[i];
    }
    return nullptr;
}
