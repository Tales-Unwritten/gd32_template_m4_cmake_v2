#include "device_hc74595.hpp"
#include "systick.h"   // delay_us()

// ============================================================
//  74HC595 驱动实现
//
//  位序：MSB 先出
//  级联：缓存/数组下标 0 = 链首（离 MCU 最近）
// ============================================================

namespace
{

void init_output(io_ctrl &pin)
{
    if (pin.is_initialized())
        pin.reinit(mode_output, nopull, otype_pp, speed_low);
    else
        pin.init(mode_output, nopull, otype_pp, speed_low);
}

uint8_t clamp_cascade(uint8_t count)
{
    if (count < HC74595::MIN_CASCADE)
        return HC74595::MIN_CASCADE;
    if (count > HC74595::MAX_CASCADE)
        return HC74595::MAX_CASCADE;
    return count;
}

} // namespace

// ============================================================
//  构造 / 初始化
// ============================================================

HC74595::HC74595(io_ctrl &ds_pin, io_ctrl &shcp_pin, io_ctrl &stcp_pin,
                 uint8_t cascade_count, io_ctrl *oe_pin, io_ctrl *mr_pin)
    : HC74595(ds_pin, shcp_pin, stcp_pin, cascade_count, oe_pin, mr_pin,
              true, true, 0, 1)
{
}

HC74595::HC74595(HC74595_Config_t &cfg)
    : HC74595(cfg.ds_pin, cfg.shcp_pin, cfg.stcp_pin, cfg.cascade_count,
              cfg.oe_pin, cfg.mr_pin, cfg.clear_on_init, cfg.enable_output,
              cfg.clock_delay_us, cfg.latch_pulse_us)
{
}

HC74595::HC74595(io_ctrl &ds_pin, io_ctrl &shcp_pin, io_ctrl &stcp_pin,
                 uint8_t cascade_count, io_ctrl *oe_pin, io_ctrl *mr_pin,
                 bool clear_on_init, bool enable_output, uint16_t clock_delay_us,
                 uint16_t latch_pulse_us)
    : _ds(ds_pin)
    , _shcp(shcp_pin)
    , _stcp(stcp_pin)
    , _oe(oe_pin)
    , _mr(mr_pin)
    , _cascade_count(clamp_cascade(cascade_count))
    , _clock_delay_us(clock_delay_us)
    , _latch_pulse_us(latch_pulse_us)
    , _state{}
    , _cache_valid(false)
{
    _initPins(clear_on_init, enable_output);
}

void HC74595::_initPins(bool clear_on_init, bool enable_output)
{
    init_output(_ds);
    init_output(_shcp);
    init_output(_stcp);

    _ds.low();
    _shcp.low();   // 空闲低，上升沿移入
    _stcp.low();   // 空闲低，上升沿锁存

    if (_oe)
    {
        init_output(*_oe);
        _oe->high();   // 初始化期间先关闭输出，避免产生杂波
    }

    if (_mr)
    {
        init_output(*_mr);
        _mr->high();   // MR 高 = 不复位
    }

    if (clear_on_init)
    {
        for (uint8_t i = 0; i < _cascade_count; ++i)
            _shiftByteRaw(0x00);
        _latch();
        _cacheClear();
    }

    if (_oe && enable_output)
        _oe->low();   // OE 低有效
}

bool HC74595::isReady() const
{
    return _ds.is_initialized() && _shcp.is_initialized() && _stcp.is_initialized();
}

// ============================================================
//  基础移位
// ============================================================

void HC74595::shiftBit(bool bit)
{
    _shiftBitRaw(bit);
    _cache_valid = false;   // 单比特移位无法用字节缓存精确表示
}

void HC74595::shiftByte(uint8_t value)
{
    _shiftByteRaw(value);
    _cachePush(value);
}

void HC74595::latch()
{
    _latch();
}

void HC74595::_shiftBitRaw(bool bit)
{
    _ds.set(bit);

    if (_clock_delay_us)
        delay_us(_clock_delay_us);

    _shcp.high();   // 上升沿移入
    if (_clock_delay_us)
        delay_us(_clock_delay_us);
    _shcp.low();

    if (_clock_delay_us)
        delay_us(_clock_delay_us);
}

void HC74595::_shiftByteRaw(uint8_t value)
{
    // 74HC595 标准用法：MSB 先出
    for (uint8_t i = 0; i < 8; ++i)
    {
        _shiftBitRaw((value & 0x80u) != 0);
        value = static_cast<uint8_t>(value << 1);
    }
}

void HC74595::_latch()
{
    _stcp.high();   // 上升沿锁存到输出寄存器
    if (_latch_pulse_us)
        delay_us(_latch_pulse_us);
    _stcp.low();
}

// ============================================================
//  输出
// ============================================================

void HC74595::writeByte(uint8_t value, bool do_latch)
{
    shiftByte(value);
    if (do_latch)
        latch();
}

bool HC74595::write(const uint8_t *data, uint16_t len, bool do_latch)
{
    if (data == nullptr || len == 0)
        return false;

    for (uint16_t i = 0; i < len; ++i)
        shiftByte(data[i]);

    if (do_latch)
        latch();

    return true;
}

bool HC74595::writeCascade(const uint8_t *values, uint8_t count, bool do_latch)
{
    if (values == nullptr || count == 0 || count > _cascade_count)
        return false;

    // 链尾多余片补 0，再倒序发送：values[0] 最后进入链首
    for (uint8_t i = _cascade_count; i > count; --i)
        _shiftByteRaw(0x00);

    for (uint8_t i = count; i > 0; --i)
        _shiftByteRaw(values[i - 1]);

    _cacheClear();
    for (uint8_t i = 0; i < count; ++i)
        _state[i] = values[i];

    if (do_latch)
        latch();

    return true;
}

bool HC74595::writeWord(uint16_t value, bool do_latch)
{
    if (_cascade_count < 2)
        return false;

    for (uint8_t i = _cascade_count; i > 2; --i)
        _shiftByteRaw(0x00);

    _shiftByteRaw(static_cast<uint8_t>(value >> 8));
    _shiftByteRaw(static_cast<uint8_t>(value));

    _cacheClear();
    _state[0] = static_cast<uint8_t>(value);          // 链首 = 低字节
    _state[1] = static_cast<uint8_t>(value >> 8);     // 后一片 = 高字节

    if (do_latch)
        latch();

    return true;
}

bool HC74595::writeDWord(uint32_t value, bool do_latch)
{
    if (_cascade_count < 4)
        return false;

    for (uint8_t i = _cascade_count; i > 4; --i)
        _shiftByteRaw(0x00);

    _shiftByteRaw(static_cast<uint8_t>(value >> 24));
    _shiftByteRaw(static_cast<uint8_t>(value >> 16));
    _shiftByteRaw(static_cast<uint8_t>(value >> 8));
    _shiftByteRaw(static_cast<uint8_t>(value));

    _cacheClear();
    for (uint8_t i = 0; i < 4; ++i)
        _state[i] = static_cast<uint8_t>(value >> (8 * i));

    if (do_latch)
        latch();

    return true;
}

void HC74595::clear(bool do_latch)
{
    for (uint8_t i = 0; i < _cascade_count; ++i)
        _shiftByteRaw(0x00);

    _cacheClear();

    if (do_latch)
        latch();
}

bool HC74595::setAll(bool value, bool do_latch)
{
    const uint8_t v = value ? 0xFFu : 0x00u;
    for (uint8_t i = 0; i < _cascade_count; ++i)
        _state[i] = v;
    _cache_valid = true;

    return update(do_latch);
}

// ============================================================
//  缓存式按位 / 按片操作
// ============================================================

bool HC74595::setBit(uint16_t index, bool value, bool do_latch)
{
    if (!_cache_valid || index >= bitCount())
        return false;

    const uint8_t chip = static_cast<uint8_t>(index / 8u);
    const uint8_t mask = static_cast<uint8_t>(1u << (index % 8u));

    if (value)
        _state[chip] |= mask;
    else
        _state[chip] &= static_cast<uint8_t>(~mask);

    return update(do_latch);
}

bool HC74595::getBit(uint16_t index, bool &value) const
{
    if (!_cache_valid || index >= bitCount())
        return false;

    const uint8_t chip = static_cast<uint8_t>(index / 8u);
    const uint8_t mask = static_cast<uint8_t>(1u << (index % 8u));
    value = (_state[chip] & mask) != 0;
    return true;
}

bool HC74595::setByte(uint8_t chip, uint8_t value, bool do_latch)
{
    if (!_cache_valid || chip >= _cascade_count)
        return false;

    _state[chip] = value;
    return update(do_latch);
}

bool HC74595::getByte(uint8_t chip, uint8_t &value) const
{
    if (!_cache_valid || chip >= _cascade_count)
        return false;

    value = _state[chip];
    return true;
}

bool HC74595::getState(uint8_t *out, uint8_t count) const
{
    if (!_cache_valid || out == nullptr || count == 0 || count > _cascade_count)
        return false;

    for (uint8_t i = 0; i < count; ++i)
        out[i] = _state[i];

    return true;
}

bool HC74595::update(bool do_latch)
{
    if (!_cache_valid)
        return false;

    // 先发链尾，最后发链首，使 _state[0] 停在离 MCU 最近的一片
    for (uint8_t i = _cascade_count; i > 0; --i)
        _shiftByteRaw(_state[i - 1]);

    if (do_latch)
        latch();

    return true;
}

void HC74595::_cachePush(uint8_t value)
{
    if (!_cache_valid)
        return;

    for (uint8_t i = _cascade_count - 1; i > 0; --i)
        _state[i] = _state[i - 1];
    _state[0] = value;
}

void HC74595::_cacheClear()
{
    for (uint8_t i = 0; i < MAX_CASCADE; ++i)
        _state[i] = 0x00;
    _cache_valid = true;
}

// ============================================================
//  输出使能 / 复位
// ============================================================

void HC74595::enableOutput()
{
    if (_oe)
        _oe->low();   // OE 低有效
}

void HC74595::disableOutput()
{
    if (_oe)
        _oe->high();
}

bool HC74595::isOutputEnabled() const
{
    if (_oe == nullptr)
        return true;   // 未接 OE 视为常使能
    return _oe->read() == Low;
}

bool HC74595::pulseMasterReset(uint16_t low_us)
{
    if (_mr == nullptr)
        return false;

    _mr->low();   // MR 低有效：清空移位寄存器
    if (low_us)
        delay_us(low_us);
    _mr->high();

    _cache_valid = false;   // 移位寄存器已被清空，缓存不再可信
    return true;
}
