#pragma once
//
//    FILE: device_hc74595.hpp
// PURPOSE: 74HC595 8 位移位寄存器（串行输入 / 并行输出，支持多片级联）
//
//  设计说明：
//   - 引脚统一使用 inter_io_ctrl.hpp 的 io_ctrl 抽象，本驱动不直接调用
//     GD32 SDK
//   - DS / SHCP / STCP 三线必须；OE（输出使能，低有效）与 MR（主复位，
//     低有效）可选，未接时配置为 nullptr
//   - 构造时自动初始化引脚。默认会先把移位寄存器/输出寄存器清零，再按
//     配置决定是否使能 OE，保证上电状态确定
//   - 片内缓存：驱动维护一份“链首 → 链尾”的输出字节缓存，因此支持
//     setBit()/setByte() 等按位、按片修改，无需调用者自己保存状态
//   - 无堆分配、无异常、无浮点
//
//  级联顺序（重要）：
//     - 数组/缓存下标 0 = 链首（离 MCU 最近的一片）
//     - 下标 N-1 = 链尾（最后一片）
//     - 位下标 0 = 链首 Q0，位下标 8*N-1 = 链尾 Q7
//     - write*() 接口均按“逻辑输出值”定义，内部自动处理倒序发送
//
//  接线（多片级联）：
//     MCU DS      → 第 1 片 DS
//     第 n 片 Q7' → 第 n+1 片 DS
//     MCU SHCP    → 所有片 SHCP
//     MCU STCP    → 所有片 STCP
//     MCU OE      → 所有片 OE（可选，低有效）
//     MCU MR      → 所有片 MR（可选，低有效）
//
//  时序：
//     DS 在 SHCP 上升沿移入移位寄存器；STCP 上升沿把移位寄存器锁存到
//     输出寄存器。write*() 默认写完自动锁存；需要连续移位时传
//     do_latch = false，最后再调用 latch()。
//
//  典型用法：
//     HC74595 hc(ds, shcp, stcp, 2, &oe, &mr);
//     hc.writeWord(0x1234);   // 链首 = 0x34，链尾 = 0x12
//     hc.setBit(0, true);     // 链首 Q0 = 1，并自动锁存
//

#ifdef __cplusplus

#include "inter_io_ctrl.hpp"
#include <cstdint>

/**
 * @brief 74HC595 完整配置
 *
 * @note ds_pin / shcp_pin / stcp_pin 是 io_ctrl 对象，使用本结构构造驱动时
 *       必须保证 cfg 的生命周期长于 HC74595 对象（驱动内部保存引用）。
 */
struct HC74595_Config_t
{
    io_ctrl ds_pin;      // 串行数据输入（DS / SER）
    io_ctrl shcp_pin;    // 移位时钟（SHCP / SRCLK），上升沿移入
    io_ctrl stcp_pin;    // 锁存时钟（STCP / RCLK），上升沿锁存

    io_ctrl *oe_pin = nullptr;   // 输出使能（低有效），nullptr = 未接
    io_ctrl *mr_pin = nullptr;   // 主复位（低有效），nullptr = 未接

    uint8_t cascade_count = 1;   // 级联片数，范围 1..HC74595::MAX_CASCADE

    bool clear_on_init = true;   // 构造时清零移位/输出寄存器
    bool enable_output = true;   // 构造完成后是否使能 OE（仅 OE 已接时有效）

    uint16_t clock_delay_us = 0; // SHCP 每个边沿后的延时（0 = 不加延时）
    uint16_t latch_pulse_us = 1; // STCP 高电平宽度（µs）
};

class HC74595
{
  public:
    static constexpr uint8_t MIN_CASCADE = 1;
    static constexpr uint8_t MAX_CASCADE = 16;
    static constexpr uint16_t MAX_BITS = static_cast<uint16_t>(MAX_CASCADE) * 8u;

    /**
     * @brief 构造并初始化引脚（常用配置）
     * @param ds_pin        串行数据输入（DS / SER）
     * @param shcp_pin      移位时钟（SHCP / SRCLK）
     * @param stcp_pin      锁存时钟（STCP / RCLK）
     * @param cascade_count 级联片数，超出范围自动钳位到 1..MAX_CASCADE
     * @param oe_pin        输出使能 OE（低有效），nullptr = 未接
     * @param mr_pin        主复位 MR（低有效），nullptr = 未接
     */
    HC74595(io_ctrl &ds_pin, io_ctrl &shcp_pin, io_ctrl &stcp_pin,
            uint8_t cascade_count = 1, io_ctrl *oe_pin = nullptr,
            io_ctrl *mr_pin = nullptr);

    /**
     * @brief 使用完整配置构造
     * @param cfg 完整配置（引脚、级联数、初始化行为、时序参数）
     * @note  cfg 必须比本对象活得久
     */
    explicit HC74595(HC74595_Config_t &cfg);

    HC74595(const HC74595 &) = delete;
    HC74595 &operator=(const HC74595 &) = delete;
    HC74595(HC74595 &&) = delete;
    HC74595 &operator=(HC74595 &&) = delete;

    // ── 状态查询 ──────────────────────────────────────────

    /** @brief 必需引脚是否都已初始化 */
    [[nodiscard]] bool isReady() const;

    [[nodiscard]] uint8_t cascadeCount() const noexcept
    {
        return _cascade_count;
    }

    /** @brief 总输出位数（8 * cascade_count） */
    [[nodiscard]] uint16_t bitCount() const noexcept
    {
        return static_cast<uint16_t>(_cascade_count) * 8u;
    }

    [[nodiscard]] bool hasOutputEnable() const noexcept
    {
        return _oe != nullptr;
    }

    [[nodiscard]] bool hasMasterReset() const noexcept
    {
        return _mr != nullptr;
    }

    // ── 基础移位 ──────────────────────────────────────────

    /**
     * @brief 移入 1 位（MSB 语义由调用者保证；不产生 STCP 锁存）
     * @param bit true = 移入 1，false = 移入 0
     * @note  单比特操作会破坏内部输出缓存，之后 getBit()/setBit() 需先
     *        调用 write*() 或 clear() 重建缓存
     */
    void shiftBit(bool bit);

    /**
     * @brief 移入 1 字节（MSB 先出；不产生 STCP 锁存）
     * @param value 要移入的字节，bit7 先发送
     */
    void shiftByte(uint8_t value);

    /** @brief STCP 锁存脉冲：把移位寄存器内容送到输出寄存器 */
    void latch();

    // ── 输出（逻辑值接口，自动维护缓存） ──────────────────

    /**
     * @brief 写入 1 字节并默认锁存（级联时向链首推入，旧数据后移）
     * @param value    要写入的字节
     * @param do_latch true = 写完自动锁存；false = 只移位，稍后手动 latch()
     */
    void writeByte(uint8_t value, bool do_latch = true);

    /**
     * @brief 连续移入 len 字节（先发送的字节最终停在链尾）
     * @param data     要发送的数据缓冲区
     * @param len      要发送的字节数，按 data[0] → data[len-1] 顺序发送
     * @param do_latch true = 写完自动锁存；false = 只移位，稍后手动 latch()
     * @return false = data 为空或 len == 0
     */
    bool write(const uint8_t *data, uint16_t len, bool do_latch = true);

    /**
     * @brief 按片顺序写入：values[0] = 链首，values[count-1] = 链首后第 count-1 片
     * @param values   输出值数组，values[0] 对应链首
     * @param count    写入片数，范围 1..cascadeCount()
     * @param do_latch true = 写完自动锁存；false = 只移位，稍后手动 latch()
     * @return false = values 为空、count 为 0 或 count > cascadeCount()
     * @note  未写入的链尾片输出 0x00
     */
    bool writeCascade(const uint8_t *values, uint8_t count, bool do_latch = true);

    /**
     * @brief 写 16 位：低字节 → 链首，高字节 → 链首的后一片
     * @param value    要写入的 16 位数据
     * @param do_latch true = 写完自动锁存；false = 只移位，稍后手动 latch()
     * @return false = 级联片数不足 2
     * @note  多余的链尾片输出 0x00
     */
    bool writeWord(uint16_t value, bool do_latch = true);

    /**
     * @brief 写 32 位：byte0 → 链首，byte3 → 链首的后三片
     * @param value    要写入的 32 位数据
     * @param do_latch true = 写完自动锁存；false = 只移位，稍后手动 latch()
     * @return false = 级联片数不足 4
     * @note  多余的链尾片输出 0x00
     */
    bool writeDWord(uint32_t value, bool do_latch = true);

    /**
     * @brief 移入全 0 并锁存，清除所有输出
     * @param do_latch true = 清空移位寄存器后立即锁存；false = 只清移位寄存器
     */
    void clear(bool do_latch = true);

    /**
     * @brief 所有片输出相同值（0x00 / 0xFF）
     * @param value     true = 所有位输出 1，false = 所有位输出 0
     * @param do_latch true = 写完自动锁存；false = 只移位，稍后手动 latch()
     * @return false = 内部缓存无效
     */
    bool setAll(bool value, bool do_latch = true);

    // ── 缓存式按位 / 按片操作 ─────────────────────────────

    /**
     * @brief 修改单个输出位并刷新整条链
     * @param index    位下标：0 = 链首 Q0，bitCount()-1 = 链尾 Q7
     * @param value    true = 置 1，false = 置 0
     * @param do_latch true = 刷新后自动锁存；false = 只移位，稍后手动 latch()
     * @return false = 缓存无效或 index 越界
     */
    bool setBit(uint16_t index, bool value, bool do_latch = true);

    /**
     * @brief 读取单个输出位（读缓存，不访问硬件）
     * @param index 位下标：0 = 链首 Q0，bitCount()-1 = 链尾 Q7
     * @param value 输出参数：读取到的位值
     * @return false = 缓存无效或 index 越界（此时 value 不变）
     */
    bool getBit(uint16_t index, bool &value) const;

    /**
     * @brief 修改某一片的 8 位输出并刷新整条链
     * @param chip     片下标：0 = 链首，cascadeCount()-1 = 链尾
     * @param value    该片的 8 位输出值
     * @param do_latch true = 刷新后自动锁存；false = 只移位，稍后手动 latch()
     * @return false = 缓存无效或 chip 越界
     */
    bool setByte(uint8_t chip, uint8_t value, bool do_latch = true);

    /**
     * @brief 读取某一片的输出缓存
     * @param chip  片下标：0 = 链首，cascadeCount()-1 = 链尾
     * @param value 输出参数：读取到的 8 位输出值
     * @return false = 缓存无效或 chip 越界（此时 value 不变）
     */
    bool getByte(uint8_t chip, uint8_t &value) const;

    /**
     * @brief 复制缓存：out[0] = 链首，out[count-1] = 链首后第 count-1 片
     * @param out   输出缓冲区，容量至少为 count 字节
     * @param count 要复制的片数，范围 1..cascadeCount()
     * @return false = 缓存无效、out 为空或 count 非法
     */
    bool getState(uint8_t *out, uint8_t count) const;

    /**
     * @brief 把当前缓存重新移入并锁存
     * @param do_latch true = 移入后自动锁存；false = 只移位，稍后手动 latch()
     * @return false = 缓存无效
     */
    bool update(bool do_latch = true);

    /** @brief 标记缓存失效（外部直接操作过引脚时使用） */
    void invalidateCache() noexcept
    {
        _cache_valid = false;
    }

    [[nodiscard]] bool isCacheValid() const noexcept
    {
        return _cache_valid;
    }

    // ── 输出使能 / 复位 ───────────────────────────────────

    /** @brief OE 拉低，允许输出（OE 未接时无操作） */
    void enableOutput();
    /** @brief OE 拉高，输出高阻（OE 未接时无操作） */
    void disableOutput();
    /** @brief OE 未接视为常使能；已接时读回实际电平 */
    [[nodiscard]] bool isOutputEnabled() const;

    /**
     * @brief MR 复位脉冲：拉低 low_us 后再拉高，清空移位寄存器
     * @param low_us MR 保持低电平的时间（µs），0 = 不额外延时
     * @return false = 未接 MR
     * @note  MR 只清移位寄存器，输出寄存器保持不变；要同时清输出请用
     *        clear()。调用后内部缓存失效
     */
    bool pulseMasterReset(uint16_t low_us = 1);

    // ── 时序配置 ──────────────────────────────────────────

    /**
     * @brief 设置 SHCP 每个边沿后的延时，长线/低速器件可适当加大
     * @param us 延时时间（µs），0 = 不加延时
     */
    void setClockDelayUs(uint16_t us) noexcept
    {
        _clock_delay_us = us;
    }
    [[nodiscard]] uint16_t clockDelayUs() const noexcept
    {
        return _clock_delay_us;
    }

    /**
     * @brief 设置 STCP 高电平宽度
     * @param us 高电平宽度（µs），0 = 不额外延时
     */
    void setLatchPulseUs(uint16_t us) noexcept
    {
        _latch_pulse_us = us;
    }
    [[nodiscard]] uint16_t latchPulseUs() const noexcept
    {
        return _latch_pulse_us;
    }

  private:
    /**
     * @brief 完整构造（供两个公开构造函数委托）
     * @param ds_pin        串行数据输入（DS / SER）
     * @param shcp_pin      移位时钟（SHCP / SRCLK）
     * @param stcp_pin      锁存时钟（STCP / RCLK）
     * @param cascade_count 级联片数，内部钳位到 1..MAX_CASCADE
     * @param oe_pin        输出使能 OE（低有效），nullptr = 未接
     * @param mr_pin        主复位 MR（低有效），nullptr = 未接
     * @param clear_on_init true = 构造时清零移位/输出寄存器
     * @param enable_output true = 构造完成后使能 OE（仅 OE 已接时有效）
     * @param clock_delay_us SHCP 每个边沿后的延时（µs）
     * @param latch_pulse_us STCP 高电平宽度（µs）
     * @note  定义在 .cpp 中，避免头文件依赖 systick/delay
     */
    HC74595(io_ctrl &ds_pin, io_ctrl &shcp_pin, io_ctrl &stcp_pin,
            uint8_t cascade_count, io_ctrl *oe_pin, io_ctrl *mr_pin,
            bool clear_on_init, bool enable_output, uint16_t clock_delay_us,
            uint16_t latch_pulse_us);

    /**
     * @brief 初始化引脚并按配置清屏/使能输出
     * @param clear_on_init true = 清零移位/输出寄存器
     * @param enable_output true = 初始化完成后使能 OE（仅 OE 已接时有效）
     */
    void _initPins(bool clear_on_init, bool enable_output);

    /** @brief 产生一次 STCP 锁存脉冲（使用 _latch_pulse_us） */
    void _latch();

    /**
     * @brief 底层移入 1 位，不维护缓存
     * @param bit true = 移入 1，false = 移入 0
     */
    void _shiftBitRaw(bool bit);

    /**
     * @brief 底层移入 1 字节（MSB 先出），不维护缓存
     * @param value 要移入的字节
     */
    void _shiftByteRaw(uint8_t value);

    /**
     * @brief 缓存有效时向链首推入 1 字节，旧数据向链尾移动
     * @param value 要推入缓存的字节
     */
    void _cachePush(uint8_t value);

    /** @brief 清零整个缓存并标记为有效 */
    void _cacheClear();

    io_ctrl &_ds;
    io_ctrl &_shcp;
    io_ctrl &_stcp;
    io_ctrl *_oe;
    io_ctrl *_mr;

    uint8_t _cascade_count;
    uint16_t _clock_delay_us;
    uint16_t _latch_pulse_us;

    uint8_t _state[MAX_CASCADE];   // 链首 → 链尾；bit0 = 该片 Q0
    bool _cache_valid;
};

#endif /* __cplusplus */
