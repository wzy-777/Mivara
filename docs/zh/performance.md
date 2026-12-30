# 性能

> [文档索引](../README.md) · [返回 README](../../README.md) · [English](../en/performance.md)

本页汇总 Mivara 的带宽与延迟数据。推流与编解码的实现路径见[架构与协议](architecture.md)，端口与链路要求见[网络与防火墙](network.md)。

## 带宽（未压缩 RGB24）

| 分辨率 | 30 FPS | 60 FPS |
|--------|--------|--------|
| 1280×720 | ~125 MB/s | ~250 MB/s |
| 1920×1080 | ~280 MB/s | ~560 MB/s |
| 2560×1440 | ~500 MB/s | ~1 GB/s |

未压缩传输只用于 `--codec raw` 的本地诊断，带宽远高于编码流。各编码方式在推流链路中的位置见[架构与协议](architecture.md)。

## 延迟

| 连接 | 典型值 |
|------|--------|
| 千兆有线 | < 5 ms |
| 5 GHz WiFi | 10–15 ms |
| 2.4 GHz WiFi | 20–35 ms |

链路的带宽与防火墙要求见[网络与防火墙](network.md)。
