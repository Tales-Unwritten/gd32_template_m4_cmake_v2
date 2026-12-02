#include "device_fs2711.hpp"
#include "systick.h"   // get_tick()

// ============================================================
//  FS2711 寄存器（不对外公开）
//
//  典型操作顺序（详见 file/fs2711.md）：
//    1) 扫描：0x40 = 1
//    2) 发现 PDO：0x41=2 → 500ms → 0x42=21(PD) → 0x41=1
//       → 2000ms → 读 0xC0..0xDB → 0x41=2
//    3) 申请：0x46=idx|(idx<<4)，按协议写 0xF4..0xF7 / 0xDE，再 0x43=1
//    4) 停止：0x41 = 2
// ============================================================

namespace
{

constexpr uint8_t REG_SCAN_START  = 0x40; // [0] W1C 启动协议扫描
constexpr uint8_t REG_PROT_REQ    = 0x41; // [0] 进入协议 [1] 停止协议
constexpr uint8_t REG_PROT_SEL    = 0x42; // [4:0] 协议编号
constexpr uint8_t REG_VOL_REQ     = 0x43; // [0] 开始申请 [1] 停止申请
constexpr uint8_t REG_PROT_IDX    = 0x46; // [2:0] 起始 PDO [6:4] 结束 PDO
constexpr uint8_t REG_PROT_RST    = 0x49; // [0] r_prot_rstn（低有效）
constexpr uint8_t REG_SYS_RST     = 0x4A; // [0] W1C 系统复位
constexpr uint8_t REG_DPDM        = 0x51; // DP/DM 控制
constexpr uint8_t REG_MODE_CFG    = 0xA0; // [2] source [1] monitor [0] po
constexpr uint8_t REG_INT_STATE0  = 0xB1; // 中断/状态 0（RC）
constexpr uint8_t REG_INT_STATE1  = 0xB2; // 中断/状态 1（RC）
constexpr uint8_t REG_PDO_BASE    = 0xC0; // PDO 1..7，每组 4 字节
constexpr uint8_t REG_REQ_CURRENT = 0xDE; // 0xDC~0xDF 的电流字段低字节
constexpr uint8_t REG_VOL_CFG     = 0xF4; // 0xF4~0xF7 电压配置（小端）
constexpr uint8_t REG_PROT_EXIST  = 0xF8; // 0xF8~0xFB 协议能力位

constexpr uint16_t PPS_STEP_MV    = 20;
constexpr uint16_t PPS_MAX_MA     = 6350; // [6:0] × 50 mA

} // namespace

// ============================================================
//  构造 / 初始化
// ============================================================

FS2711::FS2711(i2c_bus *bus, uint8_t addr)
    : _dev(bus, addr)
{
}

FS2711::FS2711(i2c_bus *bus, uint8_t addr, const Config &cfg)
    : _dev(bus, addr)
    , _cfg(cfg)
{
}

FS2711::~FS2711() = default;

void FS2711::init()
{
    _current = Protocol::None;
    _target = Protocol::None;
    _pdos = PdoList{};
    _state = State::Idle;
    _job = Job::None;
    _stepCount = 0;
    _step = 0;
    _waiting = false;
    _deadline = 0;
    _err = ERR_OK;
    (void)isConnected();
}

bool FS2711::isConnected()
{
    return _dev.ping();
}

uint8_t FS2711::getLastError() const
{
    return static_cast<uint8_t>(_err);
}

// ============================================================
//  私有寄存器访问
//
//  freedom_write/freedom_read 按“高字节先发/先收”工作，而 FS2711 的
//  32 位寄存器是小端布局（低地址 = 低字节），因此这里显式做字节反转。
// ============================================================

bool FS2711::_writeReg8(uint8_t reg, uint8_t value)
{
    _dev.freedom_write(reg, value, 1);
    return _dev.lastError() == 0;
}

bool FS2711::_readReg8(uint8_t reg, uint8_t &value)
{
    uint64_t raw = 0;
    if (!_dev.freedom_read(reg, &raw, 1))
    {
        return false;
    }
    value = static_cast<uint8_t>(raw & 0xFF);
    return true;
}

bool FS2711::_writeReg32(uint8_t reg, uint32_t value)
{
    // 发送顺序：reg+0(LSB) → reg+3(MSB)
    const uint32_t packed = ((value & 0x000000FFu) << 24) |
                            ((value & 0x0000FF00u) << 8) |
                            ((value & 0x00FF0000u) >> 8) |
                            ((value & 0xFF000000u) >> 24);
    _dev.freedom_write(reg, packed, 4);
    return _dev.lastError() == 0;
}

bool FS2711::_readReg32(uint8_t reg, uint32_t &value)
{
    uint64_t raw = 0;
    if (!_dev.freedom_read(reg, &raw, 4))
    {
        return false;
    }

    // raw 的字节顺序：b0<<24 | b1<<16 | b2<<8 | b3（b0 = reg+0 = LSB）
    const uint32_t v = static_cast<uint32_t>(raw);
    value = ((v & 0x000000FFu) << 24) |
            ((v & 0x0000FF00u) << 8) |
            ((v & 0x00FF0000u) >> 8) |
            ((v & 0xFF000000u) >> 24);
    return true;
}

// ============================================================
//  序列构建
// ============================================================

bool FS2711::_beginJob(Job job)
{
    if (_state == State::Busy)
    {
        return false;
    }

    _job = job;
    _state = State::Busy;
    _err = ERR_OK;
    _stepCount = 0;
    _step = 0;
    _waiting = false;
    _deadline = 0;
    return true;
}

bool FS2711::_finishBuild()
{
    if (_err != ERR_OK)
    {
        _state = State::Error;
        return false;
    }

    // 无需切换（目标协议已经激活）时直接完成
    if (_stepCount == 0)
    {
        _current = _target;
        _state = State::Done;
    }
    return true;
}

bool FS2711::_reject(Err err)
{
    _err = err;
    _state = State::Error;
    return false;
}

bool FS2711::_seqAdd8(uint8_t reg, uint8_t value, uint16_t wait_ms)
{
    if (_stepCount >= MAX_STEPS)
    {
        _err = ERR_SEQUENCE;
        return false;
    }

    Step &s = _steps[_stepCount++];
    s.op = Op::Write8;
    s.reg = reg;
    s.u8 = value;
    s.u32 = 0;
    s.wait_ms = wait_ms;
    return true;
}

bool FS2711::_seqAdd32(uint8_t reg, uint32_t value, uint16_t wait_ms)
{
    if (_stepCount >= MAX_STEPS)
    {
        _err = ERR_SEQUENCE;
        return false;
    }

    Step &s = _steps[_stepCount++];
    s.op = Op::Write32;
    s.reg = reg;
    s.u8 = 0;
    s.u32 = value;
    s.wait_ms = wait_ms;
    return true;
}

bool FS2711::_seqAddReadPdos()
{
    if (_stepCount >= MAX_STEPS)
    {
        _err = ERR_SEQUENCE;
        return false;
    }

    Step &s = _steps[_stepCount++];
    s.op = Op::ReadPdos;
    s.reg = 0;
    s.u8 = 0;
    s.u32 = 0;
    s.wait_ms = 0;
    return true;
}

// 协议切换前缀：
//   PD/PPS 之外：stop → 500 ms → select → start → 3000 ms
//   PPS：stop → 500 ms → select PD → start → 100 ms
//        → select PPS → start → 3000 ms
void FS2711::_buildEnter(Protocol p)
{
    _target = p;

    if (_current == p)
    {
        return;
    }

    if (p == Protocol::PPS)
    {
        _seqAdd8(REG_PROT_REQ, 0x02, _cfg.stop_delay_ms);
        _seqAdd8(REG_PROT_SEL, static_cast<uint8_t>(Protocol::PD));
        _seqAdd8(REG_PROT_REQ, 0x01, _cfg.pps_pre_delay_ms);
        _seqAdd8(REG_PROT_SEL, static_cast<uint8_t>(Protocol::PPS));
        _seqAdd8(REG_PROT_REQ, 0x01, _cfg.enter_delay_ms);
    }
    else
    {
        _seqAdd8(REG_PROT_REQ, 0x02, _cfg.stop_delay_ms);
        _seqAdd8(REG_PROT_SEL, static_cast<uint8_t>(p));
        _seqAdd8(REG_PROT_REQ, 0x01, _cfg.enter_delay_ms);
    }
}

// ============================================================
//  状态机
// ============================================================

void FS2711::poll()
{
    if (_state != State::Busy)
    {
        return;
    }

    uint32_t now = get_tick();
    if (_waiting)
    {
        if (static_cast<int32_t>(now - _deadline) < 0)
        {
            return;
        }
        _waiting = false;
    }

    while (_step < _stepCount)
    {
        const Step &s = _steps[_step];

        bool ok = false;
        switch (s.op)
        {
        case Op::Write8:
            ok = _writeReg8(s.reg, s.u8);
            break;
        case Op::Write32:
            ok = _writeReg32(s.reg, s.u32);
            break;
        case Op::ReadPdos:
            ok = _readPdoRegisters();
            break;
        }

        if (!ok)
        {
            _err = ERR_I2C;
            // 失败时无法确定芯片停在了哪个协议，保守地让下次重新进入
            if (_job != Job::Scan)
            {
                _current = Protocol::None;
            }
            _state = State::Error;
            return;
        }

        ++_step;

        if (s.wait_ms != 0)
        {
            _deadline = get_tick() + s.wait_ms;
            _waiting = true;
            return;
        }
    }

    if (_job != Job::Scan)
    {
        _current = _target;
    }
    _state = State::Done;
}

void FS2711::abort()
{
    _state = State::Idle;
    _job = Job::None;
    _stepCount = 0;
    _step = 0;
    _waiting = false;
    _deadline = 0;
}

// ============================================================
//  非阻塞请求
// ============================================================

bool FS2711::requestScan()
{
    if (!_beginJob(Job::Scan))
    {
        return false;
    }

    _seqAdd8(REG_SCAN_START, 0x01);
    return _finishBuild();
}

bool FS2711::requestSystemReset()
{
    if (!_beginJob(Job::SystemReset))
    {
        return false;
    }

    _target = Protocol::None;
    _current = Protocol::None;
    _pdos = PdoList{};

    _seqAdd8(REG_SYS_RST, 0x01, _cfg.system_reset_delay_ms);
    return _finishBuild();
}

bool FS2711::requestPortReset()
{
    if (!_beginJob(Job::PortReset))
    {
        return false;
    }

    _target = Protocol::None;
    _current = Protocol::None;
    _pdos = PdoList{};

    _seqAdd8(REG_MODE_CFG, 0x02);                       // 断开 Rd
    _seqAdd8(REG_PROT_RST, 0x00, _cfg.reset_delay_ms);  // 端口复位
    _seqAdd8(REG_MODE_CFG, 0x00);
    _seqAdd8(REG_PROT_RST, 0x01);
    return _finishBuild();
}

bool FS2711::requestEnterProtocol(Protocol p)
{
    if (_state == State::Busy)
    {
        return false;
    }

    if (p == Protocol::None ||
        static_cast<uint8_t>(p) > static_cast<uint8_t>(Protocol::PD))
    {
        return _reject(ERR_PARAM);
    }

    if (!_beginJob(Job::EnterProtocol))
    {
        return false;
    }

    _buildEnter(p);
    return _finishBuild();
}

bool FS2711::requestOpenPD(uint8_t pdoIndex)
{
    if (_state == State::Busy)
    {
        return false;
    }

    if (pdoIndex >= MAX_PDO)
    {
        return _reject(ERR_PARAM);
    }

    // PDO 列表已知时做一次校验；未知时只检查下标（芯片自行裁决）
    if (_pdos.count > 0)
    {
        const Pdo &p = _pdos.pdo[pdoIndex];
        if (!p.valid || p.type != PdoType::Fixed)
        {
            return _reject(ERR_PARAM);
        }
    }

    if (!_beginJob(Job::OpenPD))
    {
        return false;
    }

    _buildEnter(Protocol::PD);
    _seqAdd8(REG_PROT_IDX, static_cast<uint8_t>(pdoIndex | (pdoIndex << 4)));
    _seqAdd8(REG_VOL_REQ, 0x01);
    return _finishBuild();
}

bool FS2711::requestOpenPPS(uint8_t pdoIndex, uint16_t start_mV,
                            uint16_t end_mV, uint16_t max_mA)
{
    if (_state == State::Busy)
    {
        return false;
    }

    if (pdoIndex >= MAX_PDO)
    {
        return _reject(ERR_PARAM);
    }

    // PPS 电压编码依赖该 PDO 的 min_mV，必须先发现 PDO
    if (_pdos.count == 0)
    {
        return _reject(ERR_NO_PDO);
    }

    const Pdo &p = _pdos.pdo[pdoIndex];
    if (!p.valid || p.type != PdoType::PPS)
    {
        return _reject(ERR_PARAM);
    }

    if (start_mV > end_mV || start_mV < p.min_mV || end_mV > p.max_mV)
    {
        return _reject(ERR_PARAM);
    }

    if (max_mA == 0 || max_mA > p.max_mA || max_mA > PPS_MAX_MA)
    {
        return _reject(ERR_PARAM);
    }

    const uint32_t lo = (start_mV - p.min_mV) / PPS_STEP_MV;
    const uint32_t hi = (end_mV - p.min_mV) / PPS_STEP_MV;
    if (lo > 0x1FFFu || hi > 0x1FFFu)
    {
        return _reject(ERR_PARAM);
    }

    if (!_beginJob(Job::OpenPPS))
    {
        return false;
    }

    _buildEnter(Protocol::PPS);
    _seqAdd8(REG_PROT_IDX, static_cast<uint8_t>(pdoIndex | (pdoIndex << 4)));
    _seqAdd8(REG_REQ_CURRENT, static_cast<uint8_t>(max_mA / 50));
    _seqAdd32(REG_VOL_CFG, lo | (hi << 16));
    _seqAdd8(REG_VOL_REQ, 0x01);
    return _finishBuild();
}

bool FS2711::_requestFixed(Protocol p, uint16_t volt_mV)
{
    uint8_t code = 0;
    if (!_fixedCode(volt_mV, code))
    {
        return _reject(ERR_PARAM);
    }

    if (!_beginJob(Job::OpenFixed))
    {
        return false;
    }

    _buildEnter(p);
    _seqAdd32(REG_VOL_CFG, static_cast<uint32_t>(code) |
                           (static_cast<uint32_t>(code) << 16));
    _seqAdd8(REG_VOL_REQ, 0x01);
    return _finishBuild();
}

bool FS2711::_requestScaled(Protocol p, uint16_t volt_mV,
                            uint16_t base_mV, uint16_t step_mV, uint16_t max_mV)
{
    if (volt_mV < base_mV || step_mV == 0)
    {
        return _reject(ERR_PARAM);
    }

    if (max_mV != 0 && volt_mV > max_mV)
    {
        return _reject(ERR_PARAM);
    }

    const uint32_t n = static_cast<uint32_t>(volt_mV - base_mV) / step_mV;
    if (n > 0x1FFFu)
    {
        return _reject(ERR_PARAM);
    }

    if (!_beginJob(Job::OpenScaled))
    {
        return false;
    }

    _buildEnter(p);
    _seqAdd32(REG_VOL_CFG, n | (n << 16));
    _seqAdd8(REG_VOL_REQ, 0x01);
    return _finishBuild();
}

bool FS2711::requestOpenQC2(uint16_t volt_mV)
{
    if (_state == State::Busy)
    {
        return false;
    }
    return _requestFixed(Protocol::QC2A, volt_mV);
}

bool FS2711::requestOpenAFC(uint16_t volt_mV)
{
    if (_state == State::Busy)
    {
        return false;
    }
    return _requestFixed(Protocol::AFC, volt_mV);
}

bool FS2711::requestOpenFCP(uint16_t volt_mV)
{
    if (_state == State::Busy)
    {
        return false;
    }
    return _requestFixed(Protocol::FCP, volt_mV);
}

bool FS2711::requestOpenQC3(uint16_t volt_mV)
{
    if (_state == State::Busy)
    {
        return false;
    }
    return _requestScaled(Protocol::QC3A, volt_mV, 3600, 200, 0);
}

bool FS2711::requestOpenSCP(uint16_t volt_mV)
{
    if (_state == State::Busy)
    {
        return false;
    }
    return _requestScaled(Protocol::SCP, volt_mV, 3300, 10, 0);
}

bool FS2711::requestOpenHiSCP(uint16_t volt_mV)
{
    if (_state == State::Busy)
    {
        return false;
    }
    return _requestScaled(Protocol::HiSCP, volt_mV, 5500, 10, 11000);
}

bool FS2711::requestDiscoverPdos()
{
    if (!_beginJob(Job::DiscoverPdos))
    {
        return false;
    }

    _target = Protocol::None;
    _pdos = PdoList{};   // 旧列表作废，失败时保持为空

    // 官方流程：stop → 500 ms → select PD → start → 2000 ms
    //          → 读 7 组 PDO → stop → 500 ms
    _seqAdd8(REG_PROT_REQ, 0x02, _cfg.stop_delay_ms);
    _seqAdd8(REG_PROT_SEL, static_cast<uint8_t>(Protocol::PD));
    _seqAdd8(REG_PROT_REQ, 0x01, _cfg.pdo_ready_delay_ms);
    _seqAddReadPdos();
    _seqAdd8(REG_PROT_REQ, 0x02, _cfg.stop_delay_ms);
    return _finishBuild();
}

// ============================================================
//  PDO 读取 / 解析
// ============================================================

bool FS2711::_readPdoRegisters()
{
    PdoList list{};

    for (uint8_t i = 0; i < MAX_PDO; ++i)
    {
        uint64_t raw = 0;
        if (!_dev.freedom_read(static_cast<uint8_t>(REG_PDO_BASE + i * 4u),
                               &raw, 4))
        {
            return false;
        }

        // freedom_read 高字节先收：b0 = 0xC0+i*4（PDO 低字节）
        const uint8_t b0 = static_cast<uint8_t>((raw >> 24) & 0xFF);
        const uint8_t b1 = static_cast<uint8_t>((raw >> 16) & 0xFF);
        const uint8_t b2 = static_cast<uint8_t>((raw >> 8) & 0xFF);
        const uint8_t b3 = static_cast<uint8_t>(raw & 0xFF);

        Pdo &p = list.pdo[i];
        p.raw[0] = b0;
        p.raw[1] = b1;
        p.raw[2] = b2;
        p.raw[3] = b3;

        if (b0 == 0)
        {
            continue;   // 空 PDO
        }

        p.valid = true;
        if ((b3 & 0xC0u) != 0)
        {
            // PPS
            p.type = PdoType::PPS;
            p.min_mV = static_cast<uint16_t>(b1) * 100u;
            p.max_mV = static_cast<uint16_t>(
                ((b2 >> 1) + ((b3 & 0x01u) << 7)) * 100u);
            p.max_mA = static_cast<uint16_t>((b0 & 0x7Fu) * 50u);
        }
        else
        {
            // 固定电压
            p.type = PdoType::Fixed;
            p.min_mV = static_cast<uint16_t>(
                ((b1 >> 2) + ((b2 & 0x0Fu) << 6)) * 50u);
            p.max_mV = p.min_mV;
            p.max_mA = static_cast<uint16_t>(
                (b0 + ((b1 & 0x03u) << 8)) * 10u);
        }

        ++list.count;
    }

    _pdos = list;
    return true;
}

const FS2711::Pdo *FS2711::getPdo(uint8_t index) const
{
    if (index >= MAX_PDO)
    {
        return nullptr;
    }
    return &_pdos.pdo[index];
}

int8_t FS2711::findHighestFixedPdo() const
{
    for (int8_t i = static_cast<int8_t>(MAX_PDO) - 1; i >= 0; --i)
    {
        const Pdo &p = _pdos.pdo[i];
        if (p.valid && p.type == PdoType::Fixed)
        {
            return i;
        }
    }
    return -1;
}

bool FS2711::_fixedCode(uint16_t volt_mV, uint8_t &code)
{
    switch (volt_mV)
    {
    case 5000:  code = 0; return true;
    case 9000:  code = 1; return true;
    case 12000: code = 2; return true;
    case 20000: code = 3; return true;
    default:    return false;
    }
}

// ============================================================
//  INT 引脚
// ============================================================

void FS2711::bindIntPin(io_ctrl *pin)
{
    _intPin = pin;
}

bool FS2711::isInterruptAsserted()
{
    return (_intPin != nullptr) && (_intPin->read() == Low);
}

// ============================================================
//  状态读取
// ============================================================

FS2711::IntState0 FS2711::readIntState0()
{
    IntState0 s{};
    uint8_t v = 0;
    if (!_readReg8(REG_INT_STATE0, v))
    {
        return s;
    }

    s.valid = true;
    s.raw = v;
    s.enterASnk = (v & 0x01u) != 0;
    s.enterASrc = (v & 0x02u) != 0;
    s.peReady = (v & 0x04u) != 0;
    s.sendSoftReset = (v & 0x08u) != 0;
    s.sendHardReset = (v & 0x10u) != 0;
    s.pdDisable = (v & 0x20u) != 0;
    s.hardResetFound = (v & 0x40u) != 0;
    s.vivoRxHalf = (v & 0x80u) != 0;
    return s;
}

FS2711::IntState1 FS2711::readIntState1()
{
    IntState1 s{};
    uint8_t v = 0;
    if (!_readReg8(REG_INT_STATE1, v))
    {
        return s;
    }

    s.valid = true;
    s.raw = v;
    s.scanDone = (v & 0x01u) != 0;
    s.pdoUpdated = (v & 0x02u) != 0;
    s.voocCmd = (v & 0x04u) != 0;
    s.vivoTxDone = (v & 0x08u) != 0;
    s.vivoRxDone = (v & 0x10u) != 0;
    s.huaweiFail = (v & 0x20u) != 0;
    s.huaweiRwDone = (v & 0x40u) != 0;
    return s;
}

FS2711::ProtocolExist FS2711::readProtocolExist()
{
    ProtocolExist p{};
    uint32_t r = 0;
    if (!_readReg32(REG_PROT_EXIST, r))
    {
        return p;
    }

    p.valid = true;
    p.raw = r;
    p.apple = (r & (1u << 0)) != 0;
    p.ss2p0 = (r & (1u << 1)) != 0;
    p.bc1p2 = (r & (1u << 2)) != 0;
    p.tyc = (r & (1u << 3)) != 0;
    p.qc2a = (r & (1u << 4)) != 0;
    p.qc2b = (r & (1u << 5)) != 0;
    p.qc3a = (r & (1u << 6)) != 0;
    p.qc3b = (r & (1u << 7)) != 0;
    p.afc = (r & (1u << 8)) != 0;
    p.fcp = (r & (1u << 9)) != 0;
    p.scp = (r & (1u << 10)) != 0;
    p.hiscp = (r & (1u << 11)) != 0;
    p.vooc = (r & (1u << 12)) != 0;
    p.svooc1 = (r & (1u << 13)) != 0;
    p.vooc3 = (r & (1u << 14)) != 0;
    p.vooc4 = (r & (1u << 15)) != 0;
    p.vivo = (r & (1u << 16)) != 0;
    p.vivo2 = (r & (1u << 17)) != 0;
    p.vivo3 = (r & (1u << 18)) != 0;
    p.mtk = (r & (1u << 19)) != 0;
    p.pdpps = (r & (1u << 20)) != 0;
    p.pd2p0 = (r & (1u << 21)) != 0;
    p.pd3p0 = (r & (1u << 22)) != 0;
    return p;
}

bool FS2711::isPdoUpdated()
{
    uint8_t v = 0;
    if (!_readReg8(REG_INT_STATE1, v))
    {
        return false;
    }
    return (v & 0x02u) != 0;
}

bool FS2711::dpdmLow()
{
    if (_state == State::Busy)
    {
        return false;
    }

    if (!_writeReg8(REG_DPDM, 0x00))
    {
        _err = ERR_I2C;
        return false;
    }
    return true;
}

void FS2711::invalidateProtocolState()
{
    _current = Protocol::None;
    _pdos = PdoList{};
}

// ============================================================
//  阻塞式参考实现（保留注释，不参与编译）
//
//  与官方例程 FS2711_TEST/USER/FS2711/FS2711.c 一一对应，
//  便于上板时逐条对照。实际运行请使用上面的非阻塞状态机。
// ============================================================

/*
void FS2711::openPDBlocking(uint8_t pdoIndex)
{
    if (_current != Protocol::PD)
    {
        _writeReg8(REG_PROT_REQ, 0x02);
        delay_ms(_cfg.stop_delay_ms);

        _writeReg8(REG_PROT_SEL, static_cast<uint8_t>(Protocol::PD));
        _writeReg8(REG_PROT_REQ, 0x01);
        delay_ms(_cfg.enter_delay_ms);
    }

    _writeReg8(REG_PROT_IDX, static_cast<uint8_t>(pdoIndex | (pdoIndex << 4)));
    _writeReg8(REG_VOL_REQ, 0x01);
    _current = Protocol::PD;
}

void FS2711::openPPSBlocking(uint8_t pdoIndex, uint16_t start_mV,
                             uint16_t end_mV, uint16_t max_mA)
{
    if (_current != Protocol::PPS)
    {
        _writeReg8(REG_PROT_REQ, 0x02);
        delay_ms(_cfg.stop_delay_ms);

        _writeReg8(REG_PROT_SEL, static_cast<uint8_t>(Protocol::PD));
        _writeReg8(REG_PROT_REQ, 0x01);
        delay_ms(_cfg.pps_pre_delay_ms);

        _writeReg8(REG_PROT_SEL, static_cast<uint8_t>(Protocol::PPS));
        _writeReg8(REG_PROT_REQ, 0x01);
        delay_ms(_cfg.enter_delay_ms);
    }

    const Pdo &p = _pdos.pdo[pdoIndex];
    const uint16_t lo = static_cast<uint16_t>((start_mV - p.min_mV) / PPS_STEP_MV);
    const uint16_t hi = static_cast<uint16_t>((end_mV - p.min_mV) / PPS_STEP_MV);

    _writeReg8(REG_PROT_IDX, static_cast<uint8_t>(pdoIndex | (pdoIndex << 4)));
    _writeReg8(REG_REQ_CURRENT, static_cast<uint8_t>(max_mA / 50));
    _writeReg32(REG_VOL_CFG, static_cast<uint32_t>(lo) |
                             (static_cast<uint32_t>(hi) << 16));
    _writeReg8(REG_VOL_REQ, 0x01);
    _current = Protocol::PPS;
}

void FS2711::openFixedBlocking(Protocol p, uint8_t code)
{
    if (_current != p)
    {
        _writeReg8(REG_PROT_REQ, 0x02);
        delay_ms(_cfg.stop_delay_ms);

        _writeReg8(REG_PROT_SEL, static_cast<uint8_t>(p));
        _writeReg8(REG_PROT_REQ, 0x01);
        delay_ms(_cfg.enter_delay_ms);
    }

    _writeReg32(REG_VOL_CFG, static_cast<uint32_t>(code) |
                             (static_cast<uint32_t>(code) << 16));
    _writeReg8(REG_VOL_REQ, 0x01);
    _current = p;
}
*/
