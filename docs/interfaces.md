# 接口与数据格式

## 网页扫描接口

| 请求 | 用途 |
| --- | --- |
| `POST /api/scan` | 异步启动扫描。带请求头 `X-OpenWilo-Scan: 1`，请求体为空。接受请求时返回 `202`。 |
| `GET /api/scan` | 读取当前状态和最近一次完整的 `aps` 列表。 |
| `GET /api/scan?since=<token>` | 若 token 与当前快照匹配，仅返回状态和版本信息，省略 `aps`。 |
| `GET /api/wifi` | 读取路由器连接状态、DHCP 地址和 mDNS 名称，以及当前入口是否可配网。 |

USB 和网页共用扫描器。每轮按当地信道配置进行双频被动扫描，再针对 2.4 GHz 补扫并合并新发现的接入点。扫描期间热点延迟可能上升。

## OpenWilo 接入字段

| JSON 字段 | 含义 |
| --- | --- |
| `channel_width_mhz` | 每段带宽，单位 MHz，支持 20、40、80、160。旧固件或驱动未报告时为 `null`。 |
| `center_frequencies_mhz` | 每段的中心频率。连续信道有一项，80+80 MHz 有两项且每段带宽为 80 MHz。缺少带宽记录时为空数组，中心频率未知的项为 `null`。 |

对于连续信道，接入时将 `channel` 和 `channel_width_mhz` 映射到 OpenWilo 的 `Network.channel` 和 `Network.width`，并让 `Network.span` 优先采用串口提供的中心频率。曲线横向范围取中心频率 ± 半个带宽，峰值取 `rssi_dbm`。例如 2.4 GHz 的主信道 6 若向上扩展到 40 MHz，中心为 2447 MHz，范围为 2427–2467 MHz。若收到 80+80 MHz，按各自中心画两个 80 MHz 频段。[OpenWilo 频谱数据模型](https://github.com/miaostudio2324/OpenWilo/blob/main/Sources/OpenWiloCore/Network.swift)

5 GHz 连续 160 MHz 的中心频率按主信道所属的信道组计算。例如主信道 36 对应 5250 MHz。[160 MHz 信道组实现](https://chromium.googlesource.com/chromiumos/third_party/hostap/+/refs/tags/hostap_2_11/wpa_supplicant/op_classes.c)

也可以用串口终端以 `115200` 连接，发送带换行的 `scan`。返回 `SCAN|BEGIN|国家代码`、零条或多条 `AP|频段|主信道|RSSI|BSSID|SSID十六进制`，最后返回 `SCAN|END|AP数量`。有带宽信息时，固件在对应的 `AP` 下一行返回 `WIDTH|BSSID|主信道|每段MHz|中心频率MHz`。80+80 MHz 在行尾再附一个 `|第二段中心频率MHz`，未知的中心频率以 `0` 表示。失败时返回 `SCAN|ERROR|错误名`。
