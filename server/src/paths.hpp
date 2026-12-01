#pragma once

#include <string>
#include <utility>

// Root 指向"系统根目录"。
//
// 生产环境里 base 为空字符串，所有路径就是 /proc/...、/sys/... 这样的绝对路径；
// 单元测试把它指向一个临时目录，就能用伪造的 proc/sys 树验证解析逻辑，
// 不依赖真实设备状态，也不会误读宿主机的数据。
struct Root {
    std::string base;

    explicit Root(std::string prefix = std::string()) : base(std::move(prefix)) {}

    // absolutePath 必须是绝对路径（以 / 开头）。
    std::string file(const std::string& absolutePath) const { return base + absolutePath; }
};
