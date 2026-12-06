# duckdb-odata 开发规范

> 英文版本见 `AGENTS.md`。

本文件记录本项目在当前开发会话中实际采用的工程约定。后续在本仓库内工作时请遵循。

## 1. 工作区约定

- 优先使用绝对路径作为工具参数，例如 `<仓库根目录>/src/...`。
- `.codebuddy/` 是项目数据目录，不是临时缓存，禁止删除。
- `docs/design.md` 是本地设计稿，不入库；版本状态以 `docs/task/README.md` 和各 `docs/task/vX.md` 为准。
- 工作区中可能存在用户已有的无关改动或未跟踪文件。提交时只暂存当前任务相关路径，不要顺带提交这些文件。

## 2. 构建与验证

- 常规构建使用 `make -j16` 加速编译。
- SQL 测试：`make test`（等价于运行 `test/sql/*`）。
- HTTP 测试：`make test-http`，覆盖 `odata_http_test.py`、`odata_write_test.py`、`odata_v02_test.py`、`odata_v03_test.py`。
- 流式基准：`make bench-http`，只记录延迟、吞吐与 RSS，不设置固定阈值。
- DuckDB v1.5.6 构建：
  - 源码：`./duckdb/v1.5.6`
  - 输出目录：`build/release-1.5.6`
  - 构建成功后不要清理输出目录。
  - 兼容性修改应同时用当前版本和 v1.5.6 验证；不要声称未实际运行的检查已通过。

## 3. 代码风格与质量检查

- C++ 遵循仓库根目录的 `.clang-format` 和 `.clang-tidy`。
- 提交前运行：
  - `make format-check`
  - 如有差异，运行 `make format-fix` 后重新检查。
  - CI 的 Format Check 使用 `clang-format-11` 和 `black==24.*`，不要只依赖本机较新版本的格式化结果。
- Python 测试脚本由 `black` 管理格式；新增或修改 `test/http/*.py` 后必须跑 `make format-check`。
- 对改动的 C++ 编译单元运行 `clang-tidy`。项目启用 `WarningsAsErrors '*'`，新引入的诊断必须修复；DuckDB 头文件自身的告警可通过 `--header-filter` 限定为本项目 `src/` 后忽略。
- 报告中只写实际执行过的检查；未跑完的检查要明确说明。

## 4. DuckDB 跨版本兼容

- 跨版本差异统一通过 `src/common/duckdb_compat.hpp` 中的特性检测处理，不要依赖未导出给扩展的版本宏。
- 已知不兼容点及替代方案：
  - `Connection::Submit`（仅新版本）→ `Prepare` / `Execute`
  - `LogicalTypeId::TIMESTAMP_TZ_NS`、`TUPLE`、`TupleType`（仅新版本）→ 条件编译或移除
  - `std::make_unique<duckdb::QueryResult>`（v1.5.6 中为抽象类）→ `duckdb::make_uniq<duckdb::MaterializedQueryResult>`
- 若目标分支缺少另一分支上的兼容修复，需要有意识地把源码改动带入当前工作区，并在交付说明中注明。

## 5. 功能开发流程

- 多步骤任务先建立 todo 列表，并在开始/完成时更新状态。
- 修改功能时同步更新：
  - 对应 `docs/task/vX.md` 清单状态
  - `docs/task/README.md` 版本状态
  - `docs/odata-support.md` 支持矩阵与限制
  - `docs/security.md` 中受影响的认证、授权或配置项
- 新增测试放在 `test/sql/` 或 `test/http/`；新增 HTTP 套件时同步更新 `Makefile` 的 `test-http` 目标。
- 涉及查询编译时，字面量必须参数化，标识符只能来自实体模型并经过引用转义；不要把 URL 或用户输入直接拼进 SQL。
- 流式序列化按 DataChunk 逐行编码，避免在扩展层把结果集物化成一个大 JSON 字符串。

## 6. Git 提交

- 自动进行小步提交以保留演进过程；每次提交只覆盖一个连贯的改动，并通过相应检查后再提交。
- 仅在用户明确要求时执行 `git push`；未要求时不要推送。
- 提交信息沿用英文 conventional 风格，例如 `feat: ...`、`fix: ...`、`style: ...`，正文简述关键改动。
- 暂存前用 `git status --short` 确认范围；排除任何先前存在的无关改动或未跟踪文件，不要仅因它们处于 dirty 状态就一并提交。
- 提交后再检查 `git log` 与剩余工作区状态，确认没有误提交。

## 7. 沟通语言

- 用户使用中文时，交付说明和总结使用中文；代码、提交信息和标识符沿用英文。
