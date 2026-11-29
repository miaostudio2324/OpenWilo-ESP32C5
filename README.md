<p align="center">
  <img src="main/apple-touch-icon.png" width="84" height="84" alt="OpenWilo 双峰图标">
</p>

# OpenWilo-ESP32C5

用 ESP32-C5 扫描附近的 **2.4 GHz 和 5 GHz Wi-Fi**，在手机浏览器里查看信道重叠、信号强度和接入点详情。Web App 随固件运行在开发板上，可直连板载热点离线使用，也可以接入路由器，通过局域网 IP 或 mDNS 访问。

扫描会话可以导出为 JSON，在 [OpenWilo for macOS](https://github.com/miaostudio2324/OpenWilo) 中打开。

## 界面预览

下面的截图由项目实际网页使用演示数据渲染。竖屏同时显示两张频段图，横屏切换频段和 5 GHz 信道范围。接入点列表支持搜索 SSID 或 BSSID、按信号或信道排序，以及查看单个网络的详情。

<img src="docs/images/landscape.webp" width="880" alt="横屏 5 GHz 信道图和频段切换">

| 竖屏双频信道图 | 接入点列表 |
| :---: | :---: |
| <img src="docs/images/portrait.webp" width="275" alt="竖屏 2.4 GHz 和 5 GHz 信道分布"> | <img src="docs/images/access-points.webp" width="275" alt="接入点列表、搜索、排序和导出入口"> |

## 快速开始

### 1. 编译与烧录

需要一块 ESP32-C5 开发板、一根 USB 数据线和已激活的 **ESP-IDF 5.5.4** 环境。工程默认配置是板载 USB Serial/JTAG、16 MB Flash、中国大陆信道配置 `CN`。使用其它 Flash 容量或地区时，在 `idf.py menuconfig` 中修改 Flash 大小和 **Wi-Fi scan demo → Wi-Fi country code**。[ESP-IDF Windows 安装指南](https://docs.espressif.com/projects/esp-idf/en/v5.5.4/esp32c5/get-started/windows-setup.html)

在项目根目录运行。将 `COM4` 换成实际串口。

```shell
idf.py build
idf.py -p COM4 flash
```

首次烧录使用 `flash` 写入引导程序、分区表和应用。后续分区表兼容时可用 `idf.py -p COM4 app-flash` 只更新应用，保留热点密码和已保存的路由器配置。

### 2. 手机直连 C5 热点

1. 用串口终端以 **115200** 打开开发板串口，发送一行 `web`。回复格式是 `WEB|热点名称|密码|网页地址`。
2. 在手机的 Wi-Fi 设置里加入 `OpenWilo-C5-XXXX`，输入板子返回的密码。手机提示网络无互联网时，请保持连接。
3. 打开 [http://192.168.4.1/](http://192.168.4.1/)，点「扫描」开启自动扫描。按钮亮起时会定期扫描，再点一次停止安排下一轮。

iPhone 可在 Safari 中选择「分享 → 添加到主屏幕」，并在系统提供该选项时开启「作为 Web App 打开」。升级图标后，从主屏幕移除旧入口，再用 Safari 打开信道图并重新添加。

### 3. 从局域网访问

1. 手机连接 C5 热点，打开 [Wi-Fi 设置](http://192.168.4.1/wifi)，填入已有 Wi-Fi 的名称和密码。
2. C5 获得 DHCP 地址后会保存配置，重启后自动连接。接入路由器时，C5 热点可能跟随路由器换信道，手机如断开可重新连回 C5 热点。
3. 手机切换到同一路由器的 Wi-Fi，打开配网页显示的局域网 IP 或 `openwilo-c5-xxxx.local` 地址。若网络不转发 mDNS，使用 IP，或发串口命令 `web` 查询 `LAN|` 地址行。

板载热点仍可打开信道图和配网页。更换或忘记路由器配置时，从热点进入 Wi-Fi 设置。

<img src="docs/images/wifi-setup.webp" width="325" alt="Wi-Fi 设置页显示示例局域网 IP 和 mDNS 地址">

## 扫描与导出

- 点曲线或接入点列表中的一行查看详情，包括 RSSI、主信道、带宽、BSSID 和安全类型等。
- 隐藏 SSID 默认只出现在列表。打开该网络的详情，可以单独切换是否在信道图上显示。
- 「导出」保存最近一轮完整扫描为 OpenWilo 会话 JSON。导出文件包含可见 SSID 和 BSSID，分享前请检查内容。

也可以用 USB 从电脑发起扫描。需要 Python 3.10 或更新版本，运行前请关闭占用同一串口的监视器。

```shell
python -m pip install pyserial
python scan_wifi.py --port COM4
python scan_wifi.py --port COM4 --json
```

扫描结果与网页由开发板在本地处理。曲线按接入点的 RSSI、中心频率与带宽绘制，表示接入点的信道分布。虚线表示使用了估算的信道范围。

## 项目结构

| 路径 | 用途 |
| --- | --- |
| [`main/wifi_scan.c`](main/wifi_scan.c) | 双频扫描、信道几何与 USB 串口协议 |
| [`main/web_scan.c`](main/web_scan.c) | 热点、内嵌网页和扫描 API |
| [`main/lan_wifi.c`](main/lan_wifi.c) | 路由器接入、配置保存、局域网地址与 mDNS |
| [`main/index.html`](main/index.html)、[`main/wifi_setup.html`](main/wifi_setup.html) | 信道图与 Wi-Fi 配网页 |
| [`scan_wifi.py`](scan_wifi.py) | USB 扫描 CLI |
| [`sdkconfig.defaults`](sdkconfig.defaults)、[`dependencies.lock`](dependencies.lock) | 固件默认配置与依赖锁定 |
| [`docs/interfaces.md`](docs/interfaces.md) | 串口协议、网页接口与 OpenWilo 数据映射 |

OpenWilo 标识沿用上游项目的双峰设计。[上游版权和许可声明](docs/OpenWilo-LICENSE)
