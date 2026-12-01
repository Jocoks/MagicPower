#pragma once

// 与 Go 的 log.Printf 相同的形态：本地时间 + 消息，写到 stderr。
// APK 里的启动脚本会把 stderr 重定向到 /data/local/tmp/magicpower-web.log。
void logf(const char* format, ...) __attribute__((format(printf, 1, 2)));
