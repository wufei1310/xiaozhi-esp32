# 面包板 ESP32-S3 + Wi-Fi（bread-compact-wifi）

## 编译配置命令

**配置编译目标为 ESP32-S3：**

```bash
idf.py set-target esp32s3
```

**打开 menuconfig：**

```bash
idf.py menuconfig
```

**选择板子：**

```
Xiaozhi Assistant -> Board Type -> 面包板新版接线（ESP32-S3）
```

**编译：**

```bash
idf.py build
```

也可以用 `scripts/build.py`，屏幕型号由 `--name` 选变体决定：

```bash
python3 scripts/build.py bread-compact-wifi --name bread-compact-wifi            # SSD1306 128x32
python3 scripts/build.py bread-compact-wifi --name bread-compact-wifi-128x64     # SSD1306 128x64
```

`build.py` 每次都从空的 `sdkconfig` 开始，会重置语言和屏幕符号；要保留 `menuconfig` 里改过的内容，之后直接用 `idf.py build`，不要再跑 `build.py`。

## 自定义唤醒词（MultiNet）

本板是 ESP32-S3 + PSRAM，可以用 MultiNet 注册任意中文唤醒词，不需要训练模型，也不用改代码。以「你好小络」为例：

**1. 先用 `build.py` 生成一份基线 `sdkconfig`：**

```bash
python3 scripts/build.py bread-compact-wifi --name <variant> --wake-word disabled
```

**2. `idf.py menuconfig` 里设置：**

```
Xiaozhi Assistant -> Wake Word Implementation Type -> Multinet model (Custom Wake Word)
    Custom Wake Word            = ni hao xiao luo      # 拼音，空格分隔
    Custom Wake Word Display    = 你好小络
    Custom Wake Word Threshold  = 20                   # 1-99，越小越灵敏
ESP Speech Recognition -> Select Chinese MultiNet model -> general chinese recognition (mn7_cn)
```

**3. 编译并烧录：**

```bash
idf.py build
idf.py -p <PORT> flash
```

CMake 会自动调用 `scripts/build_default_assets.py`，把 `mn7_cn` 模型和命令词一起打进 `assets.bin`，启动日志应出现：

```
AfeAudioEngine: Model 0: mn7_cn
CustomWakeWord: Command: ni hao xiao luo, Text: 你好小络, Action: wake
AfeAudioEngine: Initialized FD AFE, detector: MultiNet
```

**注意事项：**

- 模型只能从 `assets` 分区加载，本板的分区表（`partitions/v2/16m.csv`）没有 esp-sr 的 `model` 分区。
- 这些唤醒词符号不能写进 `config.json` 的 `sdkconfig_append` 或 `sdkconfig.defaults*`，`scripts/tests/test_build.py` 会拒绝。
- 换回 esp-sr 自带的 Wakenet 模型，重新跑 `build.py --wake-word <模型名>` 即可，它会清掉上面这套符号。
- 唤醒不灵敏就调低 `Threshold`，容易误唤醒就调高，改完 `idf.py build` 重刷即可。
