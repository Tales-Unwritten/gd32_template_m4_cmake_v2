#include "FreeRTOS.h"
#include "device_fs2711.hpp"
#include "device_ina228.hpp"
#include "device_oled.hpp"
#include "device_serial.hpp"
#include "device_w25q128.hpp"
#include "function.hpp"
#include "inter_adc.hpp"
#include "inter_can.hpp"
#include "inter_exti.hpp"
#include "inter_i2c_bus.hpp"
#include "inter_i2c_dev.hpp"
#include "inter_io_ctrl.hpp"
#include "inter_soft_spi.hpp"
#include "inter_soft_uart.hpp"
#include "inter_spi.hpp"
#include "inter_usart.hpp"
#include "pc_task.hpp"
#include "protocol_conf.hpp"
#include "systick.h"
#include "task.h"

#ifdef APP_IAP
#include "iap_app.hpp"
#endif

#include <cstdio>
#include <cstring>

static TaskHandle_t xUserLedHand = NULL;
static TaskHandle_t xFlashLedHand = NULL;

/* ── 外设 ──────────────────────────────────────────── */

inter_i2c_bus i2c_bus({portE, portE, pin2, pin3}); // 软 I2C：PE2/PE3，默认 400k@240MHz
inter_i2c_bus oled_bus({portC, portC, pin1, pin2});

/* ── 软串口（测试模式：PA9/PA10，与硬件 debug_uart 同引脚，测试期间禁用硬件） ── */
soft_uart_port<256> suart({portA, pin9,  // TX
                           portA, pin10, // RX
                           soft_uart_port<256>::BAUD_115200});
/* ── INA228 配置：报警引脚 PG14（ALERT 开漏低有效，内部上拉） ── */
/* C++20 designated initializer：只配置需要的字段，其余用默认值 */
static const INA228::Config ina228_cfg = {
    .alert_port = portG,
    .alert_pin = pin14,
};

INA228 INA228_2(&i2c_bus, INA228::ADDR_0x40, ina228_cfg);
FS2711 fs2711(&i2c_bus);   // FS2711 协议诱骗控制器，7 位地址 0x2D
oled oled1(&oled_bus);

/* ── CAN 总线（CAN1 @ PB12/RX PB13/TX，双板互联 NORMAL 模式） ── */
[[maybe_unused]] static can_port can_bus({
    .periph = can_id::can1,
    .tx_port = portB,
    .tx_pin = pin13,
    .rx_port = portB,
    .rx_pin = pin12,
    .af = af9,
    .baudrate = 1000000, // 1Mbps 极限速率实测（12TQ: 60MHz/1M/12 = prescaler 5）
    .mode = CAN_NORMAL_MODE,
    .filter_bank = 15, // CAN1 标准起始 bank
});
[[maybe_unused]] static uint32_t s_can_tx_count = 0;

io_ctrl user_led(portC, pin4);
io_ctrl flash_led(portC, pin5);
io_ctrl state_led(portA, pin7);

static void xTuserled(void *led_task)
{
    (void)led_task;
    for (;;)
    {
        user_led.toggle();
        oled1.print(1, 1, "300", oled::Font::F8x16);
        vTaskDelay(pdMS_TO_TICKS(300));
    }
}
static void xTfalshled(void *falsh_task)
{
    (void)falsh_task;
    for (;;)
    {
        flash_led.toggle();
        oled1.print(1, 1, "100", oled::Font::F8x16);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void function_init(void)
{
#ifdef APP_IAP
    /* IAP：VTOR 已在 main() 设置；此处喂狗（boot 跳转前已使能 IWDG） */
    Iap_AppFeedWdt();
#endif
    // ⚠️ 测试模式：硬件 debug_uart 与软串口同引脚(PA9/10)，临时禁用硬件
    // DebugPort_Init();
    suart.init();
    // ⚠️ 双板 CAN 实测：仅初始化 CAN，跳过其他自检
    // ⚠️ 本轮验证：启用软 I2C 总线 + INA228 自检（I2C 抽象化上板验证）
    i2c_bus.init();
    fs2711.init();   // 探测 FS2711（同一条软 I2C 总线，地址 0x2D）
    oled_bus.init();
    // INA228_2.init();   // 自检内部会 reset+init，此处无需重复
    oled1.init();
    user_led.init(mode_output, pulldown, otype_pp, speed_high);
    flash_led.init(mode_output, pulldown, otype_pp, speed_high);
    state_led.init(mode_output, pulldown, otype_pp, speed_high);
    Protocol_Init();
    if (xTaskCreate(xTuserled, "user_led", 128, NULL, tskIDLE_PRIORITY+1, &xUserLedHand) != pdPASS)
    {
        for (;;)
        {
        }
    }
    if (xTaskCreate(xTfalshled, "falsh_led", 128, NULL, tskIDLE_PRIORITY+1, &xFlashLedHand) != pdPASS)
    {
        for (;;)
        {
        }
    }

#ifdef APP_IAP
    /* IAP 状态提示：激活确认进度 / 固化生效确认（升级后重启可见） */
    char iap_status[96];
    Iap_AppGetStatus(iap_status, sizeof(iap_status));
    suart.send_data((const uint8_t *)iap_status, (uint16_t)strlen(iap_status));
#endif

    // ⚠️ W25Q128 HW-SPI 验证：临时禁用双板 CAN 会话测试与 ADC 自检
    // bool ok = can_bus.init();
    // char buf[64];
    // int len = snprintf(buf, sizeof(buf), "\r\n[CAN1] NORMAL dual-board test init=%d (1Mbps, PB12/13)\r\n", ok);
    // (void)suart.send_data((const uint8_t *)buf, len);
    // // 诊断：过滤器使能位全值 + FIFO0 长度
    // len = snprintf(buf, sizeof(buf), "[CAN] DBG FW=0x%08lX FCTL=0x%08lX FIFO0=%lu\r\n",
    //                (unsigned long)CAN_FW(CAN0),
    //                (unsigned long)CAN_FCTL(CAN0),
    //                (unsigned long)can_receive_message_length_get(CAN1, CAN_FIFO0));
    // (void)suart.send_data((const uint8_t *)buf, len);
    // if (!ok)
    //     (void)suart.send_data((const uint8_t *)"[CAN1] init FAILED\r\n", 22);
}

/* ── INA228 → Modbus Input Registers ────────────────── */
#if ACTIVE_PROTOCOL == PROTOCOL_MODBUS
#include "modbus_map.hpp"
enum
{
    REG_BUSV_HI = 0,
    REG_BUSV_LO = 1,
    REG_SHUNTV_HI = 2,
    REG_SHUNTV_LO = 3,
    REG_CUR_HI = 4,
    REG_CUR_LO = 5,
    REG_PWR_HI = 6,
    REG_PWR_LO = 7,
    REG_TEMP_HI = 8,
    REG_TEMP_LO = 9,
    REG_ENERGY_3 = 10,
    REG_ENERGY_2 = 11,
    REG_ENERGY_1 = 12,
    REG_ENERGY_0 = 13,
    REG_CHARGE_3 = 14,
    REG_CHARGE_2 = 15,
    REG_CHARGE_1 = 16,
    REG_CHARGE_0 = 17,
    REG_MFR_ID = 18,
    REG_DEV_ID = 19,
    REG_ALERT = 20,
};
void UpdateModbusRegisters(void)
{
    extern uint16_t StatusBlock[];
    int32_t vm = INA228_2.getBusVoltage_mV(), sv = INA228_2.getShuntVoltage_uV();
    int32_t im = INA228_2.getCurrent_mA(), pm = INA228_2.getPower_mW(), tm = INA228_2.getTemperature_mC();
    int64_t em = INA228_2.getEnergy_mJ(), cm = INA228_2.getCharge_mC(), vu = (int64_t)vm * 1000;
    StatusBlock[REG_BUSV_HI] = (uint16_t)((uint64_t)vu >> 16);
    StatusBlock[REG_BUSV_LO] = (uint16_t)(vu);
    StatusBlock[REG_SHUNTV_HI] = (uint16_t)((uint32_t)sv >> 16);
    StatusBlock[REG_SHUNTV_LO] = (uint16_t)(sv);
    StatusBlock[REG_CUR_HI] = (uint16_t)((uint32_t)im >> 16);
    StatusBlock[REG_CUR_LO] = (uint16_t)(im);
    StatusBlock[REG_PWR_HI] = (uint16_t)((uint32_t)pm >> 16);
    StatusBlock[REG_PWR_LO] = (uint16_t)(pm);
    StatusBlock[REG_TEMP_HI] = (uint16_t)((uint32_t)tm >> 16);
    StatusBlock[REG_TEMP_LO] = (uint16_t)(tm);
    StatusBlock[REG_ENERGY_3] = (uint16_t)((uint64_t)em >> 48);
    StatusBlock[REG_ENERGY_2] = (uint16_t)((uint64_t)em >> 32);
    StatusBlock[REG_ENERGY_1] = (uint16_t)((uint64_t)em >> 16);
    StatusBlock[REG_ENERGY_0] = (uint16_t)(em);
    StatusBlock[REG_CHARGE_3] = (uint16_t)((uint64_t)cm >> 48);
    StatusBlock[REG_CHARGE_2] = (uint16_t)((uint64_t)cm >> 32);
    StatusBlock[REG_CHARGE_1] = (uint16_t)((uint64_t)cm >> 16);
    StatusBlock[REG_CHARGE_0] = (uint16_t)(cm);
    StatusBlock[REG_MFR_ID] = INA228_2.getManufacturerID();
    StatusBlock[REG_DEV_ID] = INA228_2.getDeviceID();
    StatusBlock[REG_ALERT] = INA228_2.readDiagAlertRaw();
}

/* ── FS2711 → Modbus 控制/输入寄存器 ─────────────────── */
extern uint16_t ControlBlock[];

/* 控制寄存器（Holding，基址 0x000A） */
enum
{
    FS_CTRL_CMD     = 20,   /* 0x001E 命令码 */
    FS_CTRL_ARG0    = 21,   /* 0x001F */
    FS_CTRL_ARG1    = 22,   /* 0x0020 */
    FS_CTRL_ARG2    = 23,   /* 0x0021 */
    FS_CTRL_ARG3    = 24,   /* 0x0022 */
    FS_CTRL_EXEC    = 25,   /* 0x0023 写 1 执行，固件清零 */
    FS_CTRL_PDO_SEL = 26,   /* 0x0024 选择要查看的 PDO */
};

/* 输入寄存器（Input，基址 0x0040） */
enum
{
    FS_STATE      = 21,   /* 0x0055 0=Idle 1=Busy 2=Done 3=Error */
    FS_ERR        = 22,   /* 0x0056 最近错误码 */
    FS_PROTO      = 23,   /* 0x0057 当前协议，0xFF=无 */
    FS_PDO_COUNT  = 24,   /* 0x0058 有效 PDO 数量 */
    FS_PDO_MASK   = 25,   /* 0x0059 bit i = PDO i 有效 */
    FS_PPS_MASK   = 26,   /* 0x005A bit i = PDO i 为 PPS */
    FS_PDO_VALID  = 27,   /* 0x005B 选中 PDO 有效 */
    FS_PDO_TYPE   = 28,   /* 0x005C 0=Fixed 1=PPS */
    FS_PDO_MIN    = 29,   /* 0x005D mV */
    FS_PDO_MAX    = 30,   /* 0x005E mV */
    FS_PDO_CUR    = 31,   /* 0x005F mA */
    FS_PROT_LO    = 32,   /* 0x0060 协议能力低 16 位 */
    FS_PROT_HI    = 33,   /* 0x0061 协议能力高 8 位 */
    FS_INT0       = 34,   /* 0x0062 0xB1 原始值 */
    FS_INT1       = 35,   /* 0x0063 0xB2 原始值 */
};

/* FS2711 命令码（写入 FS_CTRL_CMD） */
enum
{
    FS_CMD_SCAN        = 1,
    FS_CMD_DISCOVER    = 2,
    FS_CMD_OPEN_PD     = 3,
    FS_CMD_OPEN_PPS    = 4,
    FS_CMD_OPEN_QC2    = 5,
    FS_CMD_OPEN_QC3    = 6,
    FS_CMD_OPEN_AFC    = 7,
    FS_CMD_OPEN_FCP    = 8,
    FS_CMD_OPEN_SCP    = 9,
    FS_CMD_OPEN_HISCP  = 10,
    FS_CMD_SYS_RESET   = 11,
    FS_CMD_PORT_RESET  = 12,
    FS_CMD_DPDM_LOW    = 13,
    FS_CMD_ENTER_PROTO = 14,
    FS_CMD_READ_PROT   = 15,
    FS_CMD_READ_INT1   = 16,
    FS_CMD_ABORT       = 17,
    FS_CMD_READ_INT0   = 18,
};

static FS2711::ProtocolExist s_fs_prot{};
static FS2711::IntState0      s_fs_int0{};
static FS2711::IntState1      s_fs_int1{};

static void FS2711_ModbusExec(uint16_t cmd, uint16_t a0, uint16_t a1,
                              uint16_t a2, uint16_t a3)
{
    switch (cmd)
    {
    case FS_CMD_SCAN:        (void)fs2711.requestScan(); break;
    case FS_CMD_DISCOVER:    (void)fs2711.requestDiscoverPdos(); break;
    case FS_CMD_OPEN_PD:
        if (a0 < FS2711::MAX_PDO)
        {
            (void)fs2711.requestOpenPD(static_cast<uint8_t>(a0));
        }
        break;
    case FS_CMD_OPEN_PPS:
        if (a0 < FS2711::MAX_PDO)
        {
            (void)fs2711.requestOpenPPS(static_cast<uint8_t>(a0), a1, a2, a3);
        }
        break;
    case FS_CMD_OPEN_QC2:    (void)fs2711.requestOpenQC2(a0); break;
    case FS_CMD_OPEN_QC3:    (void)fs2711.requestOpenQC3(a0); break;
    case FS_CMD_OPEN_AFC:    (void)fs2711.requestOpenAFC(a0); break;
    case FS_CMD_OPEN_FCP:    (void)fs2711.requestOpenFCP(a0); break;
    case FS_CMD_OPEN_SCP:    (void)fs2711.requestOpenSCP(a0); break;
    case FS_CMD_OPEN_HISCP:  (void)fs2711.requestOpenHiSCP(a0); break;
    case FS_CMD_SYS_RESET:   (void)fs2711.requestSystemReset(); break;
    case FS_CMD_PORT_RESET:  (void)fs2711.requestPortReset(); break;
    case FS_CMD_DPDM_LOW:    (void)fs2711.dpdmLow(); break;
    case FS_CMD_ENTER_PROTO:
        if (a0 <= 21)
        {
            (void)fs2711.requestEnterProtocol(static_cast<FS2711::Protocol>(a0));
        }
        break;
    case FS_CMD_READ_PROT:   s_fs_prot = fs2711.readProtocolExist(); break;
    case FS_CMD_READ_INT1:   s_fs_int1 = fs2711.readIntState1(); break;
    case FS_CMD_READ_INT0:   s_fs_int0 = fs2711.readIntState0(); break;
    case FS_CMD_ABORT:       fs2711.abort(); break;
    default: break;
    }
}

static void UpdateFS2711ModbusRegisters(void)
{
    extern uint16_t StatusBlock[];

    if (ControlBlock[FS_CTRL_EXEC] != 0)
    {
        ControlBlock[FS_CTRL_EXEC] = 0;
        FS2711_ModbusExec(ControlBlock[FS_CTRL_CMD],
                          ControlBlock[FS_CTRL_ARG0],
                          ControlBlock[FS_CTRL_ARG1],
                          ControlBlock[FS_CTRL_ARG2],
                          ControlBlock[FS_CTRL_ARG3]);
    }

    const FS2711::PdoList &list = fs2711.getPdoList();
    uint8_t sel = static_cast<uint8_t>(ControlBlock[FS_CTRL_PDO_SEL]);
    if (sel >= FS2711::MAX_PDO)
    {
        sel = 0;
    }
    const FS2711::Pdo *p = fs2711.getPdo(sel);

    uint16_t mask = 0;
    uint16_t pps = 0;
    for (uint8_t i = 0; i < FS2711::MAX_PDO; i++)
    {
        const FS2711::Pdo *q = fs2711.getPdo(i);
        if (q != nullptr && q->valid)
        {
            mask = static_cast<uint16_t>(mask | (1u << i));
            if (q->type == FS2711::PdoType::PPS)
            {
                pps = static_cast<uint16_t>(pps | (1u << i));
            }
        }
    }

    StatusBlock[FS_STATE]     = static_cast<uint16_t>(fs2711.getState());
    StatusBlock[FS_ERR]       = fs2711.getLastError();
    StatusBlock[FS_PROTO]     = static_cast<uint16_t>(fs2711.currentProtocol());
    StatusBlock[FS_PDO_COUNT] = list.count;
    StatusBlock[FS_PDO_MASK]  = mask;
    StatusBlock[FS_PPS_MASK]  = pps;
    StatusBlock[FS_PDO_VALID] = (p != nullptr && p->valid) ? 1u : 0u;
    StatusBlock[FS_PDO_TYPE]  = (p != nullptr && p->valid) ? static_cast<uint16_t>(p->type) : 0u;
    StatusBlock[FS_PDO_MIN]   = (p != nullptr) ? p->min_mV : 0u;
    StatusBlock[FS_PDO_MAX]   = (p != nullptr) ? p->max_mV : 0u;
    StatusBlock[FS_PDO_CUR]   = (p != nullptr) ? p->max_mA : 0u;
    StatusBlock[FS_PROT_LO]   = static_cast<uint16_t>(s_fs_prot.raw & 0xFFFFu);
    StatusBlock[FS_PROT_HI]   = static_cast<uint16_t>((s_fs_prot.raw >> 16) & 0x00FFu);
    StatusBlock[FS_INT0]      = s_fs_int0.raw;
    StatusBlock[FS_INT1]      = s_fs_int1.raw;
}
#endif

/* ── 主循环 ──────────────────────────────────────────── */
void function_loop(void)
{
#ifdef APP_IAP
    /* IAP：周期喂狗 + 首圈上报 boot_ok（PENDING 确认窗口内） */
    Iap_AppFeedWdt();
    Iap_AppReportBootOk();
#endif
    APP_PC_Task();

#if ACTIVE_PROTOCOL == PROTOCOL_MODBUS
    UpdateFS2711ModbusRegisters();
#endif

    // ── 软串口接收轮询 ──
    suart.poll();

    // ── FS2711 非阻塞状态机（空闲时立即返回） ──
    fs2711.poll();
}
