# ImmortalWrt v25.12.2 for Ariaboard Photonicat 2 (光影猫 2 代)

本仓库基于 **[ImmortalWrt v25.12.2](https://github.com/immortalwrt/immortalwrt)** 源码修改编译，专为 **光影猫 2 代（Ariaboard Photonicat 2 / RK3576）** 进行内核级硬件适配与稳定性增强。

---

## 核心特性

- **基于 ImmortalWrt v25.12.2**：继承上游 Linux 6.12 内核架构与 ImmortalWrt 软件生态。
- **适配 RK3576 RKMPP 硬件编解码与 RGA3**：完整移植 Rockchip `rk_heaps`（DMA-BUF 内存堆）、`mpp`（RKMPP 视频编解码服务）、`rga3` 硬件加速驱动及对应设备树节点，支持 Jellyfin / FFmpeg 等应用调用 RKMPP 硬解（**注：光影猫 2 代 RK3576 硬解已实测通过；源码补丁中虽包含光影猫 1 代 RK3568 的相关设备树节点，但 1 代硬解未作测试**）。
- **外置 USB 接口默认工作在 USB 3.0 (SuperSpeed) 模式**：针对外接独立供电大容量机械硬盘盒（实测 3.5 寸 12TB 外接电源硬盘）深度优化上电与枚举握手时序，开机/重启稳定识别 USB 3.0，不掉速至 USB 2.0。

---

## 重要声明（使用与编译前必读）

> [!WARNING]
> **关于 `uhttpd` 安全漏洞声明**  
> 本源码**未修复**最新的 `uhttpd` 相关安全漏洞，保持原版状态未作修补。请勿将 Web 管理后台直接暴露于公网；如有安全加固需求，**有能力者请自行修补或替换为其他 Web 服务**。

- **默认网络与端口配置说明**：
  - 默认 LAN IP：`172.16.0.1`（见 `package/base-files/files/bin/config_generate`）
  - 默认 `uhttpd` 监听端口：`8080`（见 `package/network/services/uhttpd/files/uhttpd.config`，原为避让占用 `80` 端口的 Photonicat 管理前端服务所设；本开源仓库不包含私有/自定义前端包，如需恢复 `80` 端口可在编译前自行修改该配置文件）。
- **机型硬解测试状态说明**：
  - **光影猫 2 代（Photonicat 2 / RK3576）**：RKMPP 硬解已实测成功；
  - **光影猫 1 代（Photonicat 1 / RK3568）**：硬解**未作测试**。

---

## 外置自供电 USB 3.0 硬盘专项修改说明

以下内核与设备树修改专门为了解决 **外接独立电源的 USB 3.0 硬盘（如 3.5 寸 12TB 硬盘盒）** 在光影猫 2 代开机或热重启时，因硬盘盒桥接芯片不断电残余状态或板载 USB 3.0 Hub 尚未就绪，导致枚举失败、掉盘或降级为 USB 2.0 的问题：

### 1. 外置 USB 口物理 5V VBUS (`GPIO4_C4`) 独立时序管控

- **`target/linux/rockchip/files/arch/arm64/boot/dts/rockchip/rk3576-photonicat2.dts`**：
  - 移除了原先将 `GPIO4_C4` 锁死常开的 `vcc5v0_otg` 节点（同时将 `&u2phy0_otg` 指向内置 `vcc5v0_usb_switch`，`vcc_3v3_pcie0` 指向 `vcc5v0_sys_s5`）；
  - 将 `GPIO4_C4`（默认配置为 `pcfg_pull_down` 下拉）作为 `vbus-gpios` 移交给 `pcat-usb-wdt` 驱动独立管理。

- **`target/linux/rockchip/files/drivers/staging/photonicat-usb-wdt/photonicat-usb-wdt.c`**：
  - **开机 / 热重启阶段**：主动拉低 `GPIO4_C4`（外置口 `VBUS = 0V`）并强制保持至少 `3000ms`，确保外接自供电硬盘盒检测不到主机 VBUS 从而彻底放电重置桥接芯片（同时**绝不影响**内置 USB Wi-Fi、5G 模块和 PCIe Wi-Fi 的正常供电与运行）；
  - **板载 USB 3.0 Hub 就绪后送电**：监听到板载 GL3523 SuperSpeed Hub（`05e3:0620`）上线并稳定 `800ms` 后，自动拉高 `GPIO4_C4` 开启外置口 5V 供电（在物理电气时序上完全等效于系统开机就绪后再手动插入硬盘）；
  - **运行时独立断电重启接口**：额外提供了零警告 sysfs 控制节点 `/sys/devices/platform/pcat-usb-wdt/vbus_cycle`。运行时随时写入断电毫秒数即可单独重启外置 USB 口供电，完全不断内置 Wi-Fi / 5G：
    ```bash
    echo 3000 > /sys/devices/platform/pcat-usb-wdt/vbus_cycle
    ```

### 2. 完善 `hub.c` 双总线伴生 Hub 自动唤醒补丁

- **`target/linux/rockchip/patches-6.12/999-usb-hub-peer-port-power-cycle.patch`**：
  - 在双总线端口协同断电重枚举逻辑中补充了 `usb_autopm_get_interface`（及对应的 `usb_autopm_put_interface`），确保在对空闲伴生 SuperSpeed Hub 执行端口状态轮询与电源切换前先将其从 Runtime Suspend 唤醒，彻底消除了伴生 USB 3.0 Hub 休眠时的 `-113` 状态读取报错。

---

## 编译指南

### 1. 编译环境依赖（推荐 Debian / Ubuntu AMD64）

请使用**非 root 普通用户**在大小写敏感的 Linux 文件系统下进行编译：

```bash
sudo apt update -y
sudo apt full-upgrade -y
sudo apt install -y ack antlr3 asciidoc autoconf automake autopoint binutils bison build-essential \
  bzip2 ccache clang cmake cpio curl device-tree-compiler ecj fastjar flex gawk gettext gcc-multilib \
  g++-multilib git gnutls-dev gperf haveged help2man intltool lib32gcc-s1 libc6-dev-i386 libelf-dev \
  libglib2.0-dev libgmp3-dev libltdl-dev libmpc-dev libmpfr-dev libncurses-dev libpython3-dev \
  libreadline-dev libssl-dev libtool libyaml-dev libz-dev lld llvm lrzsz mkisofs msmtp nano \
  ninja-build p7zip p7zip-full patch pkgconf python3 python3-pip python3-ply python3-docutils \
  python3-pyelftools qemu-utils re2c rsync scons squashfs-tools subversion swig texinfo uglifyjs \
  upx-ucl unzip vim wget xmlto xxd zlib1g-dev zstd
```

### 2. 拉取 Feeds 与编译

```bash
# 1. 更新并安装官方软件源 feeds
./scripts/feeds update -a
./scripts/feeds install -a

# 2. 配置目标设备（Target System 选择 Rockchip -> Subtarget 选择 RK35xx armv8 -> Ariaboard Photonicat 2）
make menuconfig

# 3. 下载依赖源码并开始编译
make download -j8
make -j$(nproc) V=s
```

---

## 许可证与致谢

- 本项目遵循 [GPL-2.0-only](https://spdx.org/licenses/GPL-2.0-only.html) 开源许可证。
- 上游项目：[ImmortalWrt](https://github.com/immortalwrt/immortalwrt) / [OpenWrt](https://openwrt.org) / [Photonicat](https://github.com/photonicat)
