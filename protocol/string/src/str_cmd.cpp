/**
 * @file    str_cmd.c
 * @brief   字符串命令框架 —— 命令表 + 解析引擎 + 用户命令 handler
 *
 * 新增命令步骤：
 *   1. 在此文件写一个 handler 函数
 *   2. 在 g_command_table[] 中加一行
 * 删除命令步骤：
 *   1. 删掉 g_command_table[] 中对应行
 *   2. 删掉对应的 handler 函数
 */

#include "str_cmd.hpp"
#include <string.h>
#include <stdio.h>

#include "device_ina228.hpp"
#include "device_fs2711.hpp"

#ifdef APP_IAP
#include "iap_app.hpp"
#endif

/* ============================================================
 *  用户命令处理函数 —— 在此处添加/删除
 * ============================================================ */

extern INA228 INA228_2;
extern FS2711 fs2711;

/* newlib-nano 不支持 %lld，int64 统一用 (long) 转换 */

static void cmd_bus_voltage(const char *args, char *reply, size_t size) {
    (void)args;
    snprintf(reply, size, "bus_voltage=%ld mV\r\n",
             (long)INA228_2.getBusVoltage_mV());
}

static void cmd_current(const char *args, char *reply, size_t size) {
    (void)args;
    snprintf(reply, size, "current=%ld mA\r\n",
             (long)INA228_2.getCurrent_mA());
}

static void cmd_power(const char *args, char *reply, size_t size) {
    (void)args;
    snprintf(reply, size, "power=%ld mW\r\n",
             (long)INA228_2.getPower_mW());
}

static void cmd_temperature(const char *args, char *reply, size_t size) {
    (void)args;
    snprintf(reply, size, "temperature=%ld mC\r\n",
             (long)INA228_2.getTemperature_mC());
}

static void cmd_energy(const char *args, char *reply, size_t size) {
    (void)args;
    snprintf(reply, size, "energy=%ld mJ\r\n",
             (long)INA228_2.getEnergy_mJ());
}

static void cmd_charge(const char *args, char *reply, size_t size) {
    (void)args;
    snprintf(reply, size, "charge=%ld mC\r\n",
             (long)INA228_2.getCharge_mC());
}

static void cmd_shunt_voltage(const char *args, char *reply, size_t size) {
    (void)args;
    snprintf(reply, size, "shunt_voltage=%ld uV\r\n",
             (long)INA228_2.getShuntVoltage_uV());
}

static void cmd_mfr_id(const char *args, char *reply, size_t size) {
    (void)args;
    snprintf(reply, size, "manufacturer_id=0x%04X\r\n",
             INA228_2.getManufacturerID());
}

static void cmd_device_id(const char *args, char *reply, size_t size) {
    (void)args;
    snprintf(reply, size, "device_id=0x%04X\r\n",
             INA228_2.getDeviceID());
}

static void cmd_alert(const char *args, char *reply, size_t size) {
    (void)args;
    INA228_AlertFlags flags = INA228_2.readAlertFlags();
    snprintf(reply, size,
        "alert=0x%04X over_volt:%d under_volt:%d over_bus:%d "
        "under_bus:%d over_pwr:%d over_temp:%d conv_ready:%d\r\n",
        INA228_2.readDiagAlertRaw(),
        flags.shuntOverLimit, flags.shuntUnderLimit,
        flags.busOverLimit, flags.busUnderLimit,
        flags.powerOverLimit, flags.tempOverLimit,
        flags.conversionReady);
}

static void cmd_clear_alert(const char *args, char *reply, size_t size) {
    (void)args;
    INA228_2.clearAlertLatch();
    snprintf(reply, size, "alert_cleared\r\n");
}

static void cmd_all(const char *args, char *reply, size_t size) {
    (void)args;
    long bus_mv  = (long)INA228_2.getBusVoltage_mV();
    long shunt_uv = (long)INA228_2.getShuntVoltage_uV();
    long cur_ma  = (long)INA228_2.getCurrent_mA();
    long pwr_mw  = (long)INA228_2.getPower_mW();
    long temp_mc = (long)INA228_2.getTemperature_mC();
    long eng_mj  = (long)INA228_2.getEnergy_mJ();
    long chg_mc  = (long)INA228_2.getCharge_mC();
    snprintf(reply, size,
        "=== INA228 ===\r\n"
        "bus_voltage=%ld mV\r\nshunt_voltage=%ld uV\r\n"
        "current=%ld mA\r\npower=%ld mW\r\n"
        "temperature=%ld mC\r\nenergy=%ld mJ\r\ncharge=%ld mC\r\n"
        "manufacturer_id=0x%04X\r\ndevice_id=0x%04X\r\nalert=0x%04X\r\n",
        bus_mv, shunt_uv, cur_ma, pwr_mw, temp_mc, eng_mj, chg_mc,
        INA228_2.getManufacturerID(), INA228_2.getDeviceID(),
        INA228_2.readDiagAlertRaw());
}

/* ── FS2711 ─────────────────────────────────────────── */

static const char *fs_state_name(FS2711::State s)
{
    switch (s)
    {
    case FS2711::State::Idle:  return "IDLE";
    case FS2711::State::Busy:  return "BUSY";
    case FS2711::State::Done:  return "DONE";
    case FS2711::State::Error: return "ERROR";
    }
    return "?";
}

static void fs_reply(const char *what, bool ok, char *reply, size_t size)
{
    snprintf(reply, size, "fs2711 %s %s state=%s err=%u\r\n",
             what, ok ? "started" : "rejected",
             fs_state_name(fs2711.getState()),
             static_cast<unsigned>(fs2711.getLastError()));
}

static void cmd_fs2711_scan(const char *args, char *reply, size_t size)
{
    (void)args;
    fs_reply("scan", fs2711.requestScan(), reply, size);
}

static void cmd_fs2711_discover(const char *args, char *reply, size_t size)
{
    (void)args;
    fs_reply("discover", fs2711.requestDiscoverPdos(), reply, size);
}

static void cmd_fs2711_status(const char *args, char *reply, size_t size)
{
    (void)args;
    snprintf(reply, size, "fs2711 state=%s err=%u proto=%u pdo=%u\r\n",
             fs_state_name(fs2711.getState()),
             static_cast<unsigned>(fs2711.getLastError()),
             static_cast<unsigned>(fs2711.currentProtocol()),
             static_cast<unsigned>(fs2711.getPdoList().count));
}

static void cmd_fs2711_pdo(const char *args, char *reply, size_t size)
{
    if (args && *args)
    {
        unsigned idx = 0;
        if (sscanf(args, "%u", &idx) != 1 || idx >= FS2711::MAX_PDO)
        {
            snprintf(reply, size, "Error: pdo index 0..%u\r\n",
                     static_cast<unsigned>(FS2711::MAX_PDO - 1));
            return;
        }

        const FS2711::Pdo *p = fs2711.getPdo(static_cast<uint8_t>(idx));
        if (p == nullptr || !p->valid)
        {
            snprintf(reply, size, "pdo%u invalid\r\n", idx);
            return;
        }
        if (p->type == FS2711::PdoType::PPS)
        {
            snprintf(reply, size, "pdo%u PPS %u-%umV %umA\r\n",
                     idx, static_cast<unsigned>(p->min_mV),
                     static_cast<unsigned>(p->max_mV),
                     static_cast<unsigned>(p->max_mA));
        }
        else
        {
            snprintf(reply, size, "pdo%u FIX %umV %umA\r\n",
                     idx, static_cast<unsigned>(p->min_mV),
                     static_cast<unsigned>(p->max_mA));
        }
        return;
    }

    const FS2711::PdoList &list = fs2711.getPdoList();
    size_t off = static_cast<size_t>(
        snprintf(reply, size, "fs2711 pdo count=%u\r\n",
                 static_cast<unsigned>(list.count)));

    for (uint8_t i = 0; i < FS2711::MAX_PDO; i++)
    {
        const FS2711::Pdo *p = fs2711.getPdo(i);
        if (p == nullptr || !p->valid)
        {
            continue;
        }
        if (off >= size)
        {
            break;
        }

        int n;
        if (p->type == FS2711::PdoType::PPS)
        {
            n = snprintf(reply + off, size - off, "%u P %u %u %u\r\n",
                         static_cast<unsigned>(i), static_cast<unsigned>(p->min_mV),
                         static_cast<unsigned>(p->max_mV),
                         static_cast<unsigned>(p->max_mA));
        }
        else
        {
            n = snprintf(reply + off, size - off, "%u F %u %u\r\n",
                         static_cast<unsigned>(i), static_cast<unsigned>(p->min_mV),
                         static_cast<unsigned>(p->max_mA));
        }
        if (n < 0)
        {
            break;
        }
        if (static_cast<size_t>(n) >= size - off)
        {
            break;
        }
        off += static_cast<size_t>(n);
    }
}

static void cmd_fs2711_pd_max(const char *args, char *reply, size_t size)
{
    (void)args;
    int8_t idx = fs2711.findHighestFixedPdo();
    if (idx < 0)
    {
        snprintf(reply, size, "fs2711 no fixed pdo, run fs2711_discover first\r\n");
        return;
    }
    bool ok = fs2711.requestOpenPD(static_cast<uint8_t>(idx));
    snprintf(reply, size, "fs2711 pd_max idx=%d %s state=%s err=%u\r\n",
             static_cast<int>(idx), ok ? "started" : "rejected",
             fs_state_name(fs2711.getState()),
             static_cast<unsigned>(fs2711.getLastError()));
}

static void cmd_fs2711_open_pd(const char *args, char *reply, size_t size)
{
    unsigned idx = 0;
    if (!args || sscanf(args, "%u", &idx) != 1 || idx >= FS2711::MAX_PDO)
    {
        snprintf(reply, size, "Error: usage fs2711_open_pd <0..%u>\r\n",
                 static_cast<unsigned>(FS2711::MAX_PDO - 1));
        return;
    }
    fs_reply("open_pd", fs2711.requestOpenPD(static_cast<uint8_t>(idx)), reply, size);
}

static void cmd_fs2711_open_pps(const char *args, char *reply, size_t size)
{
    unsigned idx = 0, start_mv = 0, end_mv = 0, max_ma = 0;
    if (!args || sscanf(args, "%u %u %u %u", &idx, &start_mv, &end_mv, &max_ma) != 4)
    {
        snprintf(reply, size,
                 "Error: usage fs2711_open_pps <idx> <start_mV> <end_mV> <max_mA>\r\n");
        return;
    }
    fs_reply("open_pps",
             fs2711.requestOpenPPS(static_cast<uint8_t>(idx),
                                   static_cast<uint16_t>(start_mv),
                                   static_cast<uint16_t>(end_mv),
                                   static_cast<uint16_t>(max_ma)),
             reply, size);
}

static void cmd_fs2711_open(const char *args, char *reply, size_t size)
{
    unsigned proto = 0, mv = 0;
    if (!args || sscanf(args, "%u %u", &proto, &mv) != 2)
    {
        snprintf(reply, size,
                 "Error: usage fs2711_open <proto> <mV> (proto 4/6/8/9/10/11)\r\n");
        return;
    }

    bool ok = false;
    switch (proto)
    {
    case 4:  ok = fs2711.requestOpenQC2(static_cast<uint16_t>(mv)); break;
    case 6:  ok = fs2711.requestOpenQC3(static_cast<uint16_t>(mv)); break;
    case 8:  ok = fs2711.requestOpenAFC(static_cast<uint16_t>(mv)); break;
    case 9:  ok = fs2711.requestOpenFCP(static_cast<uint16_t>(mv)); break;
    case 10: ok = fs2711.requestOpenSCP(static_cast<uint16_t>(mv)); break;
    case 11: ok = fs2711.requestOpenHiSCP(static_cast<uint16_t>(mv)); break;
    default:
        snprintf(reply, size, "Error: PD/PPS use fs2711_open_pd / fs2711_open_pps\r\n");
        return;
    }
    snprintf(reply, size, "fs2711 open proto=%u mv=%u %s state=%s err=%u\r\n",
             proto, mv, ok ? "started" : "rejected",
             fs_state_name(fs2711.getState()),
             static_cast<unsigned>(fs2711.getLastError()));
}

static void cmd_fs2711_enter(const char *args, char *reply, size_t size)
{
    unsigned proto = 0;
    if (!args || sscanf(args, "%u", &proto) != 1 || proto > 21)
    {
        snprintf(reply, size, "Error: usage fs2711_enter <0..21>\r\n");
        return;
    }
    fs_reply("enter",
             fs2711.requestEnterProtocol(static_cast<FS2711::Protocol>(proto)),
             reply, size);
}

static void cmd_fs2711_protocols(const char *args, char *reply, size_t size)
{
    (void)args;
    FS2711::ProtocolExist p = fs2711.readProtocolExist();
    if (!p.valid)
    {
        snprintf(reply, size, "fs2711 protocol read failed\r\n");
        return;
    }
    snprintf(reply, size,
             "prot_exist=0x%06lX pd=%d pps=%d qc2=%d qc3=%d afc=%d fcp=%d scp=%d hiscp=%d\r\n",
             static_cast<unsigned long>(p.raw),
             (p.pd2p0 || p.pd3p0) ? 1 : 0, p.pdpps ? 1 : 0,
             (p.qc2a || p.qc2b) ? 1 : 0, (p.qc3a || p.qc3b) ? 1 : 0,
             p.afc ? 1 : 0, p.fcp ? 1 : 0, p.scp ? 1 : 0, p.hiscp ? 1 : 0);
}

static void cmd_fs2711_int(const char *args, char *reply, size_t size)
{
    (void)args;
    FS2711::IntState0 i0 = fs2711.readIntState0();
    FS2711::IntState1 i1 = fs2711.readIntState1();
    if (!i0.valid || !i1.valid)
    {
        snprintf(reply, size, "fs2711 int read failed\r\n");
        return;
    }
    snprintf(reply, size, "fs2711 int0=0x%02X int1=0x%02X\r\n",
             static_cast<unsigned>(i0.raw), static_cast<unsigned>(i1.raw));
}

static void cmd_fs2711_sys_reset(const char *args, char *reply, size_t size)
{
    (void)args;
    fs_reply("sys_reset", fs2711.requestSystemReset(), reply, size);
}

static void cmd_fs2711_port_reset(const char *args, char *reply, size_t size)
{
    (void)args;
    fs_reply("port_reset", fs2711.requestPortReset(), reply, size);
}

static void cmd_fs2711_dpdm_low(const char *args, char *reply, size_t size)
{
    (void)args;
    bool ok = fs2711.dpdmLow();
    snprintf(reply, size, "fs2711 dpdm_low %s\r\n", ok ? "ok" : "failed");
}

static void cmd_fs2711_abort(const char *args, char *reply, size_t size)
{
    (void)args;
    fs2711.abort();
    snprintf(reply, size, "fs2711 aborted\r\n");
}

#ifdef APP_IAP
/* IAP：触发进入升级模式（写请求标志后复位，boot 接管） */
static void cmd_iap_upgrade(const char *args, char *reply, size_t size) {
    (void)args;
    snprintf(reply, size, "iap_upgrade triggered, rebooting into bootloader...\r\n");
    Iap_RequestUpgrade();
}
#endif

/* ============================================================
 *  命令表 —— 在此处增删条目
 * ============================================================ */

const command_entry_t g_command_table[] = {
    { "ina228_bus_voltage",   cmd_bus_voltage   },
    { "ina228_current",       cmd_current       },
    { "ina228_power",         cmd_power         },
    { "ina228_temperature",   cmd_temperature   },
    { "ina228_energy",        cmd_energy        },
    { "ina228_charge",        cmd_charge        },
    { "ina228_shunt_voltage", cmd_shunt_voltage },
    { "ina228_mfr_id",        cmd_mfr_id        },
    { "ina228_device_id",     cmd_device_id     },
    { "ina228_alert",         cmd_alert         },
    { "ina228_clear_alert",   cmd_clear_alert   },
    { "ina228_all",           cmd_all           },
    { "fs2711_scan",          cmd_fs2711_scan           },
    { "fs2711_discover",      cmd_fs2711_discover       },
    { "fs2711_status",        cmd_fs2711_status         },
    { "fs2711_pdo",           cmd_fs2711_pdo            },
    { "fs2711_pd_max",        cmd_fs2711_pd_max         },
    { "fs2711_open_pd",       cmd_fs2711_open_pd        },
    { "fs2711_open_pps",      cmd_fs2711_open_pps       },
    { "fs2711_open",          cmd_fs2711_open           },
    { "fs2711_enter",         cmd_fs2711_enter          },
    { "fs2711_protocols",     cmd_fs2711_protocols      },
    { "fs2711_int",           cmd_fs2711_int            },
    { "fs2711_sys_reset",     cmd_fs2711_sys_reset      },
    { "fs2711_port_reset",    cmd_fs2711_port_reset     },
    { "fs2711_dpdm_low",      cmd_fs2711_dpdm_low       },
    { "fs2711_abort",         cmd_fs2711_abort          },
#ifdef APP_IAP
    { "iap_upgrade",          cmd_iap_upgrade   },
#endif
};

const uint8_t g_command_count =
    sizeof(g_command_table) / sizeof(g_command_table[0]);

/* ============================================================
 *  命令解析引擎
 * ============================================================ */

bool command_process(const char *line, char *reply, size_t size)
{
  if (!line || !*line)
  {
    snprintf(reply, size, "Error: empty command\r\n");
    return false;
  }

  /* 纯空白 → 等同空命令 */
  {
    const char *check = line;
    while (*check == ' ') check++;
    if (!*check) {
      snprintf(reply, size, "Error: empty command\r\n");
      return false;
    }
  }

  /* 提取命令名（第一个空格前的部分） */
  const char *arguments = NULL;
  const char *cursor = line;
  
  while (*cursor && *cursor != ' ')
  {
    cursor++;
  }
  size_t name_length = (size_t)(cursor - line);

  /* 提取参数部分 */
  if (*cursor == ' ')
  {
    arguments = cursor + 1;
    
    while (*arguments == ' ')
    {
      arguments++;
    }
    if (!*arguments)
    {
      arguments = NULL;
    }
  }

  /* 遍历命令表匹配 */
  for (uint8_t i = 0; i < g_command_count; i++) 
  {
    if (strlen(g_command_table[i].name) == name_length && memcmp(line, g_command_table[i].name, name_length) == 0) 
    {
      g_command_table[i].handler(arguments, reply, size);
      return true;
    }
  }

  /* 未知命令 */
  snprintf(reply, size, "Error: unknown command '%.*s'\r\n", (int)name_length,line);
  
  return false;
}
