# RFID 公交刷卡系统

基于 **Arduino + MFRC522 + OLED** 的校园公交刷卡 demo，配套一个零依赖的 **Web Serial 仪表盘**（纯单 HTML 文件，浏览器直接打开即可），通过自定义 CRC-16 协议帧与下位机通信。

## 仓库内容

| 文件 | 说明 |
| --- | --- |
| `RFID.ino` | Arduino 端固件：读卡 / 扣费 / 充值 / 授权管理 / OLED 显示 / 串口协议解析 |
| `web-serial-dashboard.html` | 上位机仪表盘（Chrome / Edge 等支持 Web Serial 的浏览器直接打开） |

## 硬件

- Arduino Mega 2560（用了 SS=53、RST=48，UNO 请改引脚）
- MFRC522 RFID 模块（13.56 MHz，MIFARE Classic 1K 卡）
- SSD1306 128×64 OLED（I²C）

## 依赖库（Arduino IDE）

- `MFRC522`
- `U8glib`

## 烧录

1. Arduino IDE 装好上面两个库
2. 选 Mega 2560 板 / 对应串口
3. 打开 `RFID.ino`，编译上传
4. 串口波特率 **115200**

## 上位机用法

1. Chrome / Edge 打开 `web-serial-dashboard.html`（必须是 `https://` 或 `file://`，HTTP 域名下 Web Serial 不可用）
2. 点 "连接串口"，选 Arduino 对应的端口
3. 通过按钮 / 输入框完成授权、充值、查询、清空、改车费等操作

> 串口监视器里手动发数字命令（`1`–`7`）也仍然兼容，方便调试。

## 通信协议（简版）

下位机 ↔ 上位机均以行为单位，格式：

```
$<BODY>*<CRC4>\n
```

- `<CRC4>`：`<BODY>` 的 CRC-16-CCITT（poly=0x1021，init=0xFFFF），4 位大写十六进制
- 上行（CMD）：`$CMD,RCHG,AMT=10*ABCD`
- 下行（EVT）：`$EVT,PAY,UID=...,BAL=...,FEE=...,DEMO=0*XXXX`

主要命令：`AUTH` / `QUERY` / `RCHG` / `CLR` / `FARE` / `RESET` / `CANCEL`
主要事件：`BOOT` / `WAIT` / `PAY` / `RCHG` / `QUERY` / `CLR` / `AUTH` / `LEFT` / `ERR`

## 关于演示卡

非 MIFARE Classic 或非默认密钥的卡读不到块内余额，会自动进入 **DEMO 模式**：仅识别 UID，余额用固件内存中的预设值（初始 20），充值/扣费只在内存里生效，下电即丢。

## License

仅供课程实验与学习参考。
