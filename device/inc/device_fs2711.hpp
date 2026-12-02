#pragma once

#ifdef __cplusplus

#include "inter_i2c_dev.hpp"
#include "inter_io_ctrl.hpp"
#include <cstdint>

// ============================================================
// FS2711 USB PD / 快充协议诱骗控制器（I2C）
//
// 芯片：无锡速芯微 FS2711Q
// I2C：数据手册为 8 位地址 0x5A → 本驱动使用 7 位地址 0x2D
//
// 功能摘要：
//  - 通过 I2C 高层命令完成 USB PD / 快充协议协商，MCU 无需实现 PHY/协议栈
//  - 支持 PD2.0/3.0（含 PPS）、QC2/3、AFC/FCP/SCP/HiSCP、VOOC/VIVO/MTK 等
//  - 典型流程：扫描协议 → 发现 PDO → 申请电压 → 读取状态
//  - 关键编码：32 位寄存器小端；PPS 电压相对 PDO 最小电压/20 mV；
//    PPS 电流 mA/50（7 位）
//  - 完整说明见 file/fs2711.md
//
// 设计说明：
//  - 只依赖 i2c_bus / inter_i2c_dev，不直接调用 GD32 SDK
//  - PDO / 电压配置寄存器为 32 位小端布局，使用一次 4 字节
//    连续读/写（数据手册支持连续读写，最大 16 Byte）
//  - 协议切换需要 500 ms / 3 s 级延时，故实际代码采用非阻塞
//    状态机：requestXxx() 只组帧，poll() 周期推进
//  - 阻塞式参考实现保留在 .cpp 注释中，便于对照官方例程
//  - 无堆分配、无异常、无浮点
//
// 用法（任务中周期调用 poll，建议 1~10 ms）：
//   FS2711 fs(&i2c_bus);
//   fs.init();
//   fs.requestDiscoverPdos();
//   while (fs.isBusy()) { fs.poll(); delay_ms(1); }
//   int8_t idx = fs.findHighestFixedPdo();
//   if (idx >= 0) fs.requestOpenPD((uint8_t)idx);
//
// 注意：
//  - poll() 不要放在中断里（内部有阻塞 I2C 事务）
//  - requestOpenPPS() 必须先 requestDiscoverPdos()，因为 PPS
//    电压编码依赖 PDO 的 min_mV
//  - 读 0xB1/0xB2 状态寄存器会清除对应中断标志（RC）
// ============================================================

class FS2711
{
  public:
    // ── I2C 地址 ──────────────────────────────────────────
    enum Addr : uint8_t
    {
        ADDR_0x2D = 0x2D,
    };

    // ── 协议编号（0x42 prot_sel） ─────────────────────────
    enum class Protocol : uint8_t
    {
        Apple = 0,  SS2P0 = 1,  BC1P2 = 2, TYC = 3,
        QC2A = 4,   QC2B = 5,   QC3A = 6,  QC3B = 7,
        AFC = 8,    FCP = 9,    SCP = 10,  HiSCP = 11,
        VOOC = 12,  SVOOC1 = 13, VOOC3 = 14, VOOC4 = 15,
        VIVO = 16,  VIVO2 = 17, VIVO3 = 18, MTK = 19,
        PPS = 20,   PD = 21,
        None = 0xFF,
        QC2 = QC2A,   // 兼容官方例程命名
        QC3 = QC3A,
    };

    enum class PdoType : uint8_t
    {
        Fixed = 0,
        PPS = 1,
    };

    struct Pdo
    {
        bool     valid = false;
        PdoType  type = PdoType::Fixed;
        uint16_t min_mV = 0;
        uint16_t max_mV = 0;
        uint16_t max_mA = 0;
        uint8_t  raw[4] = {0, 0, 0, 0};
    };

    static constexpr uint8_t MAX_PDO = 7;

    struct PdoList
    {
        uint8_t count = 0;
        Pdo     pdo[MAX_PDO];
    };

    // ── 0xB1 中断 / 状态 0 ───────────────────────────────
    struct IntState0
    {
        bool    valid = false;
        bool    enterASnk = false;      // bit0
        bool    enterASrc = false;      // bit1
        bool    peReady = false;        // bit2
        bool    sendSoftReset = false;  // bit3
        bool    sendHardReset = false;  // bit4
        bool    pdDisable = false;      // bit5
        bool    hardResetFound = false; // bit6
        bool    vivoRxHalf = false;     // bit7
        uint8_t raw = 0;
    };

    // ── 0xB2 中断 / 状态 1 ───────────────────────────────
    struct IntState1
    {
        bool    valid = false;
        bool    scanDone = false;    // bit0
        bool    pdoUpdated = false;  // bit1
        bool    voocCmd = false;     // bit2
        bool    vivoTxDone = false;  // bit3
        bool    vivoRxDone = false;  // bit4
        bool    huaweiFail = false;  // bit5
        bool    huaweiRwDone = false;// bit6
        uint8_t raw = 0;
    };

    // ── 0xF8 协议能力位 ──────────────────────────────────
    struct ProtocolExist
    {
        bool     valid = false;
        bool     apple = false;
        bool     ss2p0 = false;
        bool     bc1p2 = false;
        bool     tyc = false;
        bool     qc2a = false;
        bool     qc2b = false;
        bool     qc3a = false;
        bool     qc3b = false;
        bool     afc = false;
        bool     fcp = false;
        bool     scp = false;
        bool     hiscp = false;
        bool     vooc = false;
        bool     svooc1 = false;
        bool     vooc3 = false;
        bool     vooc4 = false;
        bool     vivo = false;
        bool     vivo2 = false;
        bool     vivo3 = false;
        bool     mtk = false;
        bool     pdpps = false;
        bool     pd2p0 = false;
        bool     pd3p0 = false;
        uint32_t raw = 0;
    };

    // ── 状态 / 错误 ──────────────────────────────────────
    enum class State : uint8_t
    {
        Idle,
        Busy,
        Done,
        Error,
    };

    enum Err : uint8_t
    {
        ERR_OK = 0,
        ERR_I2C = 1,
        ERR_PARAM = 2,
        ERR_BUSY = 3,
        ERR_NO_PDO = 4,
        ERR_SEQUENCE = 5,
    };

    // ── 非阻塞时序参数（默认值取自官方例程） ─────────────
    struct Config
    {
        uint16_t stop_delay_ms = 500;       // 停止协议后等待
        uint16_t enter_delay_ms = 3000;     // 进入 PD/PPS/QC 后等待
        uint16_t pps_pre_delay_ms = 100;    // PPS 先进入 PD 后等待
        uint16_t pdo_ready_delay_ms = 2000; // 进入 PD 后等 PDO 更新
        uint16_t reset_delay_ms = 100;      // 端口复位等待
        uint16_t system_reset_delay_ms = 500; // 系统复位后等待
    };

    // ============================================================
    //  构造 / 初始化
    // ============================================================

    explicit FS2711(i2c_bus *bus, uint8_t addr = ADDR_0x2D);        // 构造：绑定总线与 7 位地址
    explicit FS2711(i2c_bus *bus, uint8_t addr, const Config &cfg); // 构造：自定义状态机时序
    ~FS2711();                                                     // 析构

    FS2711(const FS2711 &) = delete;                               // 禁止拷贝构造
    FS2711 &operator=(const FS2711 &) = delete;                    // 禁止拷贝赋值

    /** @brief 初始化内部跟踪状态并做一次 I2C 探测 */
    void init();                                                   // 初始化跟踪状态并探测设备

    [[nodiscard]] bool isConnected();                              // I2C 地址是否有应答

    /** @brief 最近一次任务/参数校验结果（不自动清零） */
    [[nodiscard]] uint8_t getLastError() const;                    // 最近一次任务结果（不自动清零）

    // ============================================================
    //  非阻塞状态机
    // ============================================================

    /** @brief 周期调用（建议任务中每 1~10 ms 一次）推进当前任务 */
    void poll();                                                                       // 周期推进当前任务

    [[nodiscard]] State getState() const { return _state; }                            // 当前状态机状态
    [[nodiscard]] bool isBusy() const { return _state == State::Busy; }                // 是否正在执行任务
    [[nodiscard]] bool isDone() const { return _state == State::Done; }                // 任务是否已完成
    [[nodiscard]] bool hasError() const { return _state == State::Error; }             // 任务是否失败

    /** @brief 放弃当前任务（不会停止芯片已进入的协议） */
    void abort();                                                                      // 放弃当前任务

    // ============================================================
    //  INT 引脚（低有效）
    // ============================================================

    /**
     * @brief 绑定 INT 引脚
     * @param pin 已配置为 INPUT + PULLUP 的 io_ctrl，传入 nullptr 解除
     */
    void bindIntPin(io_ctrl *pin);                          // 绑定 INT 引脚（低有效）

    /** @brief INT 是否被拉低（低有效） */
    [[nodiscard]] bool isInterruptAsserted();               // INT 是否被拉低

    // ============================================================
    //  非阻塞请求（成功进入 Busy，失败返回 false 并置 Error）
    // ============================================================

    bool requestScan();                                                        // 启动协议扫描
    bool requestSystemReset();                                                 // 系统复位
    bool requestPortReset();                                                   // 端口复位（断开 Rd 后重连）
    bool requestEnterProtocol(Protocol p);                                     // 进入指定协议

    bool requestOpenPD(uint8_t pdoIndex);                                      // 申请固定 PDO 电压
    bool requestOpenPPS(uint8_t pdoIndex, uint16_t start_mV,
                        uint16_t end_mV, uint16_t max_mA);                     // 申请 PPS 电压范围与电流
    bool requestOpenQC2(uint16_t volt_mV);                                     // 申请 QC2 电压
    bool requestOpenAFC(uint16_t volt_mV);                                     // 申请 AFC 电压
    bool requestOpenFCP(uint16_t volt_mV);                                     // 申请 FCP 电压
    bool requestOpenQC3(uint16_t volt_mV);                                     // 申请 QC3 电压
    bool requestOpenSCP(uint16_t volt_mV);                                     // 申请 SCP 电压
    bool requestOpenHiSCP(uint16_t volt_mV);                                   // 申请 HiSCP 电压

    bool requestDiscoverPdos();                                                // 进入 PD 并读取 PDO 列表

    // ============================================================
    //  PDO 结果
    // ============================================================

    [[nodiscard]] const PdoList &getPdoList() const { return _pdos; }          // 最近一次 PDO 列表
    [[nodiscard]] const Pdo *getPdo(uint8_t index) const;                      // 按索引取 PDO，越界返回 nullptr

    /** @brief 从高到低找最高电压的固定 PDO，-1 = 没有 */
    [[nodiscard]] int8_t findHighestFixedPdo() const;                          // 最高电压固定 PDO，-1 = 无

    [[nodiscard]] Protocol currentProtocol() const { return _current; }        // 当前已进入的协议

    // ============================================================
    //  状态读取 / 其他
    // ============================================================

    [[nodiscard]] IntState0 readIntState0();                                    // 读状态 0（会清中断标志）
    [[nodiscard]] IntState1 readIntState1();                                    // 读状态 1（会清中断标志）
    [[nodiscard]] ProtocolExist readProtocolExist();                            // 读协议能力位

    /** @brief 读 0xB2 bit1（会清除 0xB2 的中断标志） */
    [[nodiscard]] bool isPdoUpdated();                                          // PDO 是否更新（清中断标志）

    /** @brief 拉低 DP/DM（0x51 = 0x00），Busy 时返回 false */
    bool dpdmLow();                                                             // 拉低 DP/DM

    /** @brief 外部复位后调用：清除协议跟踪与 PDO 缓存 */
    void invalidateProtocolState();                                             // 清除协议跟踪与 PDO 缓存

  private:
    enum class Job : uint8_t
    {
        None,
        Scan,
        SystemReset,
        PortReset,
        EnterProtocol,
        OpenPD,
        OpenPPS,
        OpenFixed,
        OpenScaled,
        DiscoverPdos,
    };

    enum class Op : uint8_t
    {
        Write8,
        Write32,
        ReadPdos,
    };

    struct Step
    {
        Op       op = Op::Write8;
        uint8_t  reg = 0;
        uint8_t  u8 = 0;
        uint32_t u32 = 0;
        uint16_t wait_ms = 0;
    };

    static constexpr uint8_t MAX_STEPS = 12;

    inter_i2c_dev _dev;
    Config        _cfg;
    io_ctrl      *_intPin = nullptr;

    Job      _job = Job::None;
    State    _state = State::Idle;
    Err      _err = ERR_OK;
    Protocol _current = Protocol::None;
    Protocol _target = Protocol::None;

    Step     _steps[MAX_STEPS];
    uint8_t  _stepCount = 0;
    uint8_t  _step = 0;
    bool     _waiting = false;
    uint32_t _deadline = 0;

    PdoList _pdos;

    // ── 私有寄存器访问（不对外公开） ──────────────────────
    bool _writeReg8(uint8_t reg, uint8_t value);
    bool _readReg8(uint8_t reg, uint8_t &value);
    bool _writeReg32(uint8_t reg, uint32_t value); // 小端寄存器布局
    bool _readReg32(uint8_t reg, uint32_t &value);

    // ── 序列构建 / 执行 ──────────────────────────────────
    bool _beginJob(Job job);
    bool _finishBuild();
    bool _reject(Err err);
    bool _seqAdd8(uint8_t reg, uint8_t value, uint16_t wait_ms = 0);
    bool _seqAdd32(uint8_t reg, uint32_t value, uint16_t wait_ms = 0);
    bool _seqAddReadPdos();
    void _buildEnter(Protocol p);
    bool _readPdoRegisters();

    bool _requestFixed(Protocol p, uint16_t volt_mV);
    bool _requestScaled(Protocol p, uint16_t volt_mV,
                        uint16_t base_mV, uint16_t step_mV, uint16_t max_mV);

    static bool _fixedCode(uint16_t volt_mV, uint8_t &code);
};

#endif /* __cplusplus */
