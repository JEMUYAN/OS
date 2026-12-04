# 实验五附加题四复现

课程代码基线为 `user-land-filesystem` 的 `main`（86196a9）和 `model`（960b25e）。本次在 WSL Ubuntu 22.04 使用 FUSE 2.9.9、PyTorch 2.6.0 和 CPU 测试。

1. 将压缩包中的 `fs/newfs` 文件覆盖到从课程 main 模板生成的 `fs/newfs`。保留 main 的 CMake 配置和 `bonus/`，将 model 分支的 `fs/template/tests/train.sh`、`eval.sh`、`mtrain/` 复制到该工程的 `tests/`。
2. 用当前 main 分支的用户态 ddriver 源码重新构建静态库，将 `CONFIG_DISK_SZ` 设为 `(80 * 1024 * 1024)`。链接到新建的测试工程，保留主实验的 4 MiB 驱动。在模型工程的 `include/fs.layout` 将 `DATA Map(1)` 改为 `DATA Map(10)`。程序按驱动实际容量计算布局。
3. 创建空挂载目录 `tests/mnt`，用 `build/newfs --device=/绝对路径/新建的模型镜像 -f tests/mnt` 启动。另开终端，使用装有 PyTorch、torchvision、NumPy 与 tqdm 的环境，在 `tests/` 执行 `bash train.sh`。脚本首次运行会下载 MNIST。
4. 用 `sha256sum tests/mnt/model/model.pth` 记录哈希。执行 `fusermount -u tests/mnt` 并等待前台进程退出。以同一个镜像重新挂载，确认哈希，进入 `tests/` 执行 `bash eval.sh`。
