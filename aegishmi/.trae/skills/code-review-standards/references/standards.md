# 开发规范与评审依据

> 用途：为 `code-review-standards` 提供可引用的规范要点。
> 原则：语言只决定写法，评审维度一致；团队/仓库已有规范优先于通用规范。
> 说明：CERT/MISRA 为“借鉴”而非认证；仅在相关语言与风险场景下使用。

## 1. 通用工程与评审方法

- Google Engineering Practices（评审看什么）：https://google.github.io/eng-practices/review/
  - 设计、功能、复杂度、并发安全、测试、命名、注释；注释解释 why 而非 what。
- Google “What to look for in a code review”：https://google.github.io/eng-practices/review/reviewer/looking-for.html
- SmartBear 同行评审最佳实践：https://smartbear.com/learn/code-review/best-practices-for-peer-code-review/
  - 小批量变更、清单化、先看高危项、控制单次评审规模。
- 通用设计原则：单一职责、开闭、依赖倒置；高内聚低耦合；显式错误处理；避免重复。
- 质量属性（按需）：正确性、可靠性、性能、可维护性、可测试性、安全性、可移植性。

## 2. C++

- C++ Core Guidelines：https://isocpp.org/guidelines
  - RAII/所有权、边界安全、类型安全、`const` 正确性、并发、错误处理、接口设计。
- Google C++ Style Guide：https://google.github.io/styleguide/cppguide.html
  - 头文件自包含、命名一致、值语义/RAII、禁止 C 风格转换、控制流简单。
- SEI CERT C++：https://cmu-sei.github.io/secure-coding-standards/sei-cert-cpp-coding-standard/
  - 整数溢出/窄化、字符串边界、内存泄漏/重复释放、错误码、数据竞争、多态析构。
- MISRA C++:2023（可选，关键系统借鉴）：https://misra.org.uk/product/misra-cpp2023/
  - 可预测性、显式类型、初始化、受限语言特性、错误必须处理。
- 高频缺陷：悬垂指针/引用、迭代器失效、未初始化成员、越界下标、未捕获异常、锁内回调。

## 3. C#

- Microsoft C# 编码约定：https://learn.microsoft.com/en-us/dotnet/csharp/fundamentals/coding-style/coding-conventions
  - PascalCase 类型/公开成员，camelCase 局部变量/私有字段（`_` 前缀），接口 `I` 前缀。
- .NET Framework Design Guidelines：https://learn.microsoft.com/en-us/dotnet/standard/design-guidelines/
  - 公共 API 设计、命名、异常、集合、可扩展性。
- C# 异步编程：https://learn.microsoft.com/en-us/dotnet/csharp/asynchronous-programming/
  - `async/await` 全链路；避免 `.Result`/`.Wait()` 造成死锁；`ConfigureAwait` 按场景；取消令牌。
- 高频缺陷：可空引用未处理、`IDisposable` 未释放、异常过滤缺失、LINQ 延迟执行多次枚举、`async void`。

## 4. Python

- PEP 8：https://peps.python.org/pep-0008/
  - 4 空格缩进、命名约定、导入顺序、行长度、空行。
- PEP 20（Zen of Python）：https://peps.python.org/pep-0020/
  - 显式优于隐式、简单优于复杂、可读性重要。
- Google Python Style Guide：https://google.github.io/styleguide/pyguide.html
- 类型注解 PEP 484：https://peps.python.org/pep-0484/
- 高频缺陷：可变默认参数、裸 `except`、资源未用 `with`、编码未指定、生成器耗尽、循环导入、日志格式化注入。

## 5. 其他语言

- Java：Google Java Style；Kotlin：官方 Coding Conventions。
- Go：Effective Go / Go Code Review Comments。
- JavaScript/TypeScript：Airbnb/Google Style；TypeScript 严格模式。
- 其他语言：优先使用官方风格指南 + 项目既有约定；不要跨语言硬套格式规则。

## 6. 安全与输入校验（通用）

- OWASP Top 10：https://owasp.org/www-project-top-ten/
- OWASP ASVS：https://owasp.org/www-project-application-security-verification-standard/
- 检查：鉴权 fail-closed、输入长度/类型/范围、注入（SQL/命令/模板）、敏感信息日志、反序列化、文件路径。

## 7. 领域适配（可选，不限制评审范围）

同一套维度可映射到不同领域：

- 嵌入式/工业：实时性、看门狗、通信超时与重连、故障安全、硬件边界。
- 桌面/客户端：UI 线程阻塞、生命周期、权限、离线缓存。
- Web/服务端：并发、幂等、限流、事务、N+1、缓存一致性。
- 数据/脚本：可重复性、数据类型、异常处理、资源释放、日志。

## 8. 仓库补充约定的写法

若项目有额外约定（协议常量、命名、分层、测试命令），在项目内单独维护并让本 Skill 引用；不要把项目细节写死进通用规范：

- 公共契约集中（常量/枚举/接口），禁止魔法数字。
- 新增超时/重试/并发逻辑必须可测试、可注入失败。
- 关键操作可追溯（日志/审计），错误可观测。
