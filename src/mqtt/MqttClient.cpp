#include "MqttClient.h"
#include "../../include/Config.h"
#include "../util/Logging.h"
#include "../core/ValueFormat.h"
#include <new>
#include <stdarg.h>

namespace DeyeBridge
{
    static constexpr uint32_t VictronEnergyMagic = 0x56434531;
    static constexpr uint32_t VictronEnergySaveIntervalMs = 60000;

    MqttClient *MqttClient::sVictronCallbackClient = nullptr;

    static bool IsHexDigit(char c)
    {
        return (c >= '0' && c <= '9') ||
               (c >= 'a' && c <= 'f') ||
               (c >= 'A' && c <= 'F');
    }

    static bool NormalizeVictronMac(const char *input, char *output, size_t size)
    {
        size_t length = 0;
        for (const char *p = input; *p; ++p)
        {
            if (*p == ':' || *p == '-')
            {
                continue;
            }
            if (!IsHexDigit(*p) || length >= 12)
            {
                return false;
            }
            output[length++] = (*p >= 'A' && *p <= 'F') ? static_cast<char>(*p + ('a' - 'A')) : *p;
        }
        if (length != 12 || size <= length)
        {
            output[0] = '\0';
            return false;
        }
        output[length] = '\0';
        return true;
    }

    static bool IsValidVictronKey(const char *key)
    {
        if (strlen(key) != 32)
        {
            return false;
        }
        for (size_t i = 0; i < 32; ++i)
        {
            if (!IsHexDigit(key[i]))
            {
                return false;
            }
        }
        return true;
    }

    static bool AppendJson(char *out, size_t size, size_t &used, const char *format, ...)
    {
        if (used >= size)
        {
            return false;
        }
        va_list args;
        va_start(args, format);
        const int written = vsnprintf(out + used, size - used, format, args);
        va_end(args);
        if (written < 0 || static_cast<size_t>(written) >= size - used)
        {
            return false;
        }
        used += static_cast<size_t>(written);
        return true;
    }

    static bool AppendJsonString(char *out, size_t size, size_t &used, const char *value)
    {
        if (!AppendJson(out, size, used, "\""))
        {
            return false;
        }
        for (const unsigned char *p = reinterpret_cast<const unsigned char *>(value); *p; ++p)
        {
            switch (*p)
            {
            case '"': if (!AppendJson(out, size, used, "\\\"")) return false; break;
            case '\\': if (!AppendJson(out, size, used, "\\\\")) return false; break;
            case '\b': if (!AppendJson(out, size, used, "\\b")) return false; break;
            case '\f': if (!AppendJson(out, size, used, "\\f")) return false; break;
            case '\n': if (!AppendJson(out, size, used, "\\n")) return false; break;
            case '\r': if (!AppendJson(out, size, used, "\\r")) return false; break;
            case '\t': if (!AppendJson(out, size, used, "\\t")) return false; break;
            default:
                if (*p < 0x20)
                {
                    if (!AppendJson(out, size, used, "\\u%04x", *p)) return false;
                }
                else if (!AppendJson(out, size, used, "%c", *p))
                {
                    return false;
                }
                break;
            }
        }
        return AppendJson(out, size, used, "\"");
    }

    static bool HasPinConflict(const Settings &settings)
    {
        const int pins[] = {settings.dalyRxPin, settings.dalyTxPin,
                            settings.dalyDePin, settings.dalyRePin, settings.heaterPin};
        for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i)
        {
            if (pins[i] < 0)
            {
                continue;
            }
            if (pins[i] == settings.rtuRxPin || pins[i] == settings.rtuTxPin ||
                (settings.rtuDePin > 0 && pins[i] == settings.rtuDePin))
            {
                return true;
            }
            for (size_t j = i + 1; j < sizeof(pins) / sizeof(pins[0]); ++j)
            {
                if (pins[i] != pins[j])
                {
                    continue;
                }
                const bool sharedDirectionPins = (i == 2 && j == 3);
                if (!sharedDirectionPins)
                {
                    return true;
                }
            }
        }
        return false;
    }

    void MqttClient::Init(WiFiClient &wifi, RegisterCache *cache, WriteQueue *queue,
                          const Settings &settings)
    {
        mWifi = &wifi;
        mCache = cache;
        mQueue = queue;
        mSettings = &settings;

        snprintf(mBase, sizeof(mBase), "%s/", settings.mqttBaseTopic);
        sVictronCallbackClient = this;
        if (settings.victronMac[0] || settings.victronKey[0])
        {
            if (!NormalizeVictronMac(settings.victronMac, mVictronMac, sizeof(mVictronMac)) ||
                !IsValidVictronKey(settings.victronKey))
            {
                Log::warn("Victron: configure a valid 12-digit MAC and 32-digit hex key to enable BLE");
            }
            else
            {
                mVictron.setCallback(VictronDataCallback);
                if (!mVictron.begin(5))
                {
                    Log::error("Victron: BLE initialization failed");
                }
                else if (!mVictron.addDevice("Victron Solar Charger", settings.victronMac,
                                             settings.victronKey, DEVICE_TYPE_SOLAR_CHARGER))
                {
                    Log::error("Victron: failed to add configured solar charger");
                }
                else
                {
                    mVictronConfigured = true;
                    if (!mVictronPreferences.begin("victron", false))
                    {
                        Log::error("Victron: failed to open energy counter storage");
                    }
                    else
                    {
                        mVictronPreferencesReady = true;
                        const size_t storedSize = mVictronPreferences.getBytesLength("energy");
                        if (storedSize == sizeof(VictronEnergyState))
                        {
                            VictronEnergyState stored = {};
                            if (mVictronPreferences.getBytes("energy", &stored, sizeof(stored)) == sizeof(stored) &&
                                stored.magic == VictronEnergyMagic &&
                                strcmp(stored.mac, mVictronMac) == 0)
                            {
                                mVictronEnergy = stored;
                            }
                            else
                            {
                                Log::warn("Victron: stored energy counter is invalid or belongs to another device");
                            }
                        }
                        else if (storedSize != 0)
                        {
                            Log::warn("Victron: stored energy counter has an unexpected size");
                        }
                    }
                    Log::info("Victron: BLE monitoring enabled for %s", mVictronMac);
                }
            }
        }

        mClient.setClient(*mWifi);
        mClient.setServer(settings.mqttHost, settings.mqttPort);
        mClient.setBufferSize(Config::MqttBufferBytes);
        mClient.setKeepAlive(30);
        mClient.setCallback([this](char *topic, byte *payload, unsigned int length) {
            HandleCommand(topic, payload, length);
        });

        mNextReconnectMs = 0;
        ConfigureHeater(settings);
        ConfigureDaly(settings);
    }

    void MqttClient::Topic(char *out, size_t size, const char *suffix) const
    {
        snprintf(out, size, "%s%s", mBase, suffix);
    }

    void MqttClient::SendIfConnected(const char *topic, const char *payload, bool retain)
    {
        if (!mClient.publish(topic, payload, retain))
        {
            Log::warn("MQTT: publish failed on %s", topic);
        }
    }

    void MqttClient::Connect()
    {
        char statusTopic[64];
        Topic(statusTopic, sizeof(statusTopic), "status");

        Log::info("MQTT: connecting to %s:%u as %s", mSettings->mqttHost,
                 mSettings->mqttPort, mSettings->mqttClientId);

        const bool ok = mClient.connect(
            mSettings->mqttClientId,
            mSettings->mqttUser[0] ? mSettings->mqttUser : nullptr,
            mSettings->mqttPassword[0] ? mSettings->mqttPassword : nullptr,
            statusTopic, 1, true, "offline");

        if (!ok)
        {
            Log::warn("MQTT: connect failed, state %d", mClient.state());
            return;
        }

        Log::info("MQTT: connected");
        mDiscoverySent = false;

        char setTopic[64];
        snprintf(setTopic, sizeof(setTopic), "%sset/+", mBase);
        mClient.subscribe(setTopic, 1);
        snprintf(setTopic, sizeof(setTopic), "%sbms/set/+", mBase);
        mClient.subscribe(setTopic, 1);

        SendIfConnected(statusTopic, "online", true);
    }

    void MqttClient::ProcessEvents()
    {
        ProcessDaly();

        if (mVictronConfigured)
        {
            mVictron.loop();
            UpdateVictronEnergy();
        }

        if (mSettings->mqttHost[0] == '\0')
        {
            return;
        }

        if (!mClient.connected())
        {
            const uint32_t now = millis();
            if (now >= mNextReconnectMs)
            {
                mNextReconnectMs = now + Config::MqttReconnectIntervalMs;
                Connect();
            }
            return;
        }

        mClient.loop();

        const uint32_t now = millis();
        if (!mDiscoverySent)
        {
            AdvertiseDiscovery();
            mDiscoverySent = true;
            mNextPublishMs = 0;   // publish values immediately after discovery
        }
        if (now >= mNextPublishMs)
        {
            mNextPublishMs = now + mSettings->publishIntervalMs;
            PublishValues();
        }
    }

    void MqttClient::ConfigureDaly(const Settings &settings)
    {
        const bool hasRx = settings.dalyRxPin >= 0;
        const bool hasTx = settings.dalyTxPin >= 0;
        if (!hasRx && !hasTx && settings.dalyDePin < 0 && settings.dalyRePin < 0)
        {
            return;
        }
        if (!hasRx || !hasTx || (settings.dalyDePin >= 0) != (settings.dalyRePin >= 0))
        {
            Log::warn("Daly: configure both RX/TX pins and either both or neither DE/RE pins");
            return;
        }
        if (HasPinConflict(settings))
        {
            Log::error("Daly: configured pins conflict with each other or the Deye RTU pins");
            return;
        }

        mDaly = new (std::nothrow) DalyBms(settings.dalyRxPin, settings.dalyTxPin,
                                          settings.dalyDePin, settings.dalyRePin);
        if (!mDaly)
        {
            Log::error("Daly: failed to allocate BMS driver");
            return;
        }
        mDaly->callback([this]() { CaptureDalyState(); });
        if (!mDaly->Init())
        {
            Log::error("Daly: serial initialization failed");
            delete mDaly;
            mDaly = nullptr;
            return;
        }
        mDaly->get = {};
        mDaly->get.chargeDischargeStatus = "offline";
        mDalyConfigured = true;
        Log::info("Daly: RS485 monitoring enabled (RX %d, TX %d, DE %d, RE %d)",
                  settings.dalyRxPin, settings.dalyTxPin,
                  settings.dalyDePin, settings.dalyRePin);
    }

    void MqttClient::ConfigureHeater(const Settings &settings)
    {
        if (settings.heaterPin < 0)
        {
            return;
        }
        if (HasPinConflict(settings))
        {
            Log::error("Heater: configured GPIO conflicts with Daly or Deye RTU pins");
            return;
        }

        mHeaterPin = settings.heaterPin;
        mHeaterActiveLow = settings.heaterActiveLow;
        const uint8_t offLevel = mHeaterActiveLow ? HIGH : LOW;
        digitalWrite(mHeaterPin, offLevel);
        pinMode(mHeaterPin, OUTPUT);
        mHeaterConfigured = true;
        Log::info("Heater: manual GPIO output enabled on pin %d (%s active)",
                  mHeaterPin, mHeaterActiveLow ? "LOW" : "HIGH");
    }

    void MqttClient::SetHeaterOutput(bool enabled)
    {
        if (!mHeaterConfigured)
        {
            return;
        }
        const uint8_t level = (enabled != mHeaterActiveLow) ? HIGH : LOW;
        digitalWrite(mHeaterPin, level);
        mHeaterOn = enabled;
    }

    void MqttClient::PublishHeaterState()
    {
        if (!mHeaterConfigured)
        {
            return;
        }
        char topic[80];
        snprintf(topic, sizeof(topic), "%sbms/heater/state", mBase);
        SendIfConnected(topic, mHeaterOn ? "ON" : "OFF", true);
    }

    void MqttClient::ProcessDaly()
    {
        if (!mDalyConfigured || !mDaly)
        {
            return;
        }

        const uint32_t now = millis();
        if (static_cast<int32_t>(now - mNextDalyRequestMs) < 0)
        {
            return;
        }
        mNextDalyRequestMs = now + Config::DalyPollIntervalMs;
        mDaly->loop();
    }

    void MqttClient::CaptureDalyState()
    {
        if (!mDalyConfigured || !mDaly)
        {
            return;
        }

        mDalyDataReady = false;
        const auto &bms = mDaly->get;
        const unsigned int cellCount = bms.numberOfCells > 48 ? 48 : bms.numberOfCells;
        const unsigned int tempCount = bms.numOfTempSensors > 16 ? 16 : bms.numOfTempSensors;
        size_t used = 0;
        mDalyPayload[0] = '\0';

        if (!AppendJson(mDalyPayload, sizeof(mDalyPayload), used,
                       "{\"connectionState\":%s,\"packVoltage\":%.2f,"
                       "\"packCurrent\":%.2f,\"power\":%.1f,\"packSOC\":%.1f,"
                       "\"resCapacityAh\":%.1f,\"maxCellVoltage\":%.3f,"
                       "\"maxCellNumber\":%d,\"minCellVoltage\":%.3f,"
                       "\"minCellNumber\":%d,\"cellDiff\":%d,\"tempAverage\":%d,"
                       "\"chargeDischargeStatus\":",
                       bms.connectionState ? "true" : "false",
                       bms.packVoltage, bms.packCurrent, bms.packVoltage * bms.packCurrent,
                       bms.packSOC, bms.resCapacityAh, bms.maxCellmV / 1000.0f,
                       bms.maxCellVNum, bms.minCellmV / 1000.0f, bms.minCellVNum,
                       bms.cellDiff, bms.tempAverage) ||
            !AppendJsonString(mDalyPayload, sizeof(mDalyPayload), used,
                              bms.chargeDischargeStatus ? bms.chargeDischargeStatus : "Unknown") ||
            !AppendJson(mDalyPayload, sizeof(mDalyPayload), used,
                       ",\"chargeFetState\":%s,\"disChargeFetState\":%s,"
                       "\"chargeState\":%s,\"loadState\":%s,\"cellBalanceActive\":%s,"
                       "\"bmsHeartBeat\":%d,\"bmsCycles\":%d,\"numberOfCells\":%u,"
                       "\"numOfTempSensors\":%u,\"failureCodes\":",
                       bms.chargeFetState ? "true" : "false",
                       bms.disChargeFetState ? "true" : "false",
                       bms.chargeState ? "true" : "false",
                       bms.loadState ? "true" : "false",
                       bms.cellBalanceActive ? "true" : "false",
                       bms.bmsHeartBeat, bms.bmsCycles, cellCount, tempCount) ||
            !AppendJsonString(mDalyPayload, sizeof(mDalyPayload), used,
                              mDaly->failCodeArr.c_str()))
        {
            Log::warn("Daly: MQTT state exceeds the configured packet buffer");
            return;
        }

        for (unsigned int i = 0; i < cellCount; ++i)
        {
            if (!AppendJson(mDalyPayload, sizeof(mDalyPayload), used,
                            ",\"cell_voltage_%u\":%.3f,\"cell_balance_%u\":%s",
                            i + 1, bms.cellVmV[i] / 1000.0f, i + 1,
                            bms.cellBalanceState[i] ? "true" : "false"))
            {
                Log::warn("Daly: cell data exceeds the configured MQTT packet buffer");
                return;
            }
        }
        for (unsigned int i = 0; i < tempCount; ++i)
        {
            if (!AppendJson(mDalyPayload, sizeof(mDalyPayload), used,
                            ",\"cell_temperature_%u\":%d", i + 1, bms.cellTemperature[i]))
            {
                Log::warn("Daly: temperature data exceeds the configured MQTT packet buffer");
                return;
            }
        }
        if (!AppendJson(mDalyPayload, sizeof(mDalyPayload), used, "}"))
        {
            Log::warn("Daly: MQTT state exceeds the configured packet buffer");
            return;
        }
        mDalyDataReady = true;
    }

    void MqttClient::AdvertiseDiscovery()
    {
        char topic[96];
        char payload[700];
        const char *device =
            "\"device\":{\"identifiers\":[\"deye-bridge\"],\"name\":\"Deye\","
            "\"manufacturer\":\"Deye\",\"model\":\"Hybrid Inverter (DeyeBridge)\",\"sw_version\":\"" FIRMWARE_VERSION "\"}";

        // Numeric sensors
        for (size_t i = 0; i < DeyeRegisters::kSensorCount; ++i)
        {
            const DeyeRegisters::SensorEntity &e = DeyeRegisters::kSensors[i];
            char stateTopic[72];
            char defId[56];
            snprintf(stateTopic, sizeof(stateTopic), "%ssensor/%s", mBase, e.key);
            snprintf(defId, sizeof(defId), "sensor.deye_%s", e.key);

            int n = snprintf(payload, sizeof(payload),
                "{\"def_ent_id\":\"%s\",\"name\":\"%s\",\"unique_id\":\"deye-bridge_%s\","
                "\"state_topic\":\"%s\","
                "\"availability_topic\":\"%sstatus\",",
                defId, e.name, e.key, stateTopic, mBase);
            if (e.unit)
            {
                n += snprintf(payload + n, sizeof(payload) - n, "\"unit_of_measurement\":\"%s\",", e.unit);
            }
            if (e.deviceClass)
            {
                n += snprintf(payload + n, sizeof(payload) - n, "\"device_class\":\"%s\",", e.deviceClass);
            }
            if (e.stateClass)
            {
                n += snprintf(payload + n, sizeof(payload) - n, "\"state_class\":\"%s\",", e.stateClass);
            }
            snprintf(payload + n, sizeof(payload) - n, "%s}", device);

            snprintf(topic, sizeof(topic), "homeassistant/sensor/deye-bridge/%s/config", e.key);
            SendIfConnected(topic, payload, true);
        }

        // Binary sensors
        for (size_t i = 0; i < DeyeRegisters::kBinaryCount; ++i)
        {
            const DeyeRegisters::BinaryEntity &e = DeyeRegisters::kBinaries[i];
            char stateTopic[72];
            char defId[56];
            snprintf(stateTopic, sizeof(stateTopic), "%ssensor/%s", mBase, e.key);
            snprintf(defId, sizeof(defId), "binary_sensor.deye_%s", e.key);
            snprintf(payload, sizeof(payload),
                "{\"def_ent_id\":\"%s\",\"name\":\"%s\",\"unique_id\":\"deye-bridge_%s\","
                "\"state_topic\":\"%s\",\"payload_on\":\"ON\",\"payload_off\":\"OFF\","
                "\"availability_topic\":\"%sstatus\",%s}",
                defId, e.name, e.key, stateTopic, mBase, device);
            snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/deye-bridge/%s/config", e.key);
            SendIfConnected(topic, payload, true);
        }

        // Text sensors: overall state, computed time slots
        {
            char stateTopic[72];
            snprintf(stateTopic, sizeof(stateTopic), "%ssensor/overall_state", mBase);
            snprintf(payload, sizeof(payload),
                "{\"def_ent_id\":\"sensor.deye_overall_state\","
                "\"name\":\"Overall State\",\"unique_id\":\"deye-bridge_overall_state\","
                "\"state_topic\":\"%s\",\"availability_topic\":\"%sstatus\",%s}",
                stateTopic, mBase, device);
            snprintf(topic, sizeof(topic), "homeassistant/sensor/deye-bridge/overall_state/config");
            SendIfConnected(topic, payload, true);
        }
        for (size_t i = 0; i < DeyeRegisters::kTimeSlotCount; ++i)
        {
            const DeyeRegisters::TextEntity &e = DeyeRegisters::kTimeSlots[i];
            char stateTopic[72];
            char defId[56];
            snprintf(stateTopic, sizeof(stateTopic), "%ssensor/%s", mBase, e.key);
            snprintf(defId, sizeof(defId), "sensor.deye_%s", e.key);
            snprintf(payload, sizeof(payload),
                "{\"def_ent_id\":\"%s\",\"name\":\"%s\",\"unique_id\":\"deye-bridge_%s\","
                "\"state_topic\":\"%s\",\"icon\":\"mdi:clock\","
                "\"availability_topic\":\"%sstatus\",%s}",
                defId, e.name, e.key, stateTopic, mBase, device);
            snprintf(topic, sizeof(topic), "homeassistant/sensor/deye-bridge/%s/config", e.key);
            SendIfConnected(topic, payload, true);
        }

        // Computed total PV power (legacy name "Solar Power" kept for entity ids)
        {
            char stateTopic[72];
            snprintf(stateTopic, sizeof(stateTopic), "%ssensor/solar_power", mBase);
            snprintf(payload, sizeof(payload),
                "{\"def_ent_id\":\"sensor.deye_solar_power\","
                "\"name\":\"Solar Power\",\"unique_id\":\"deye-bridge_solar_power\","
                "\"state_topic\":\"%s\",\"availability_topic\":\"%sstatus\","
                "\"unit_of_measurement\":\"W\",\"device_class\":\"power\","
                "\"state_class\":\"measurement\",%s}",
                stateTopic, mBase, device);
            snprintf(topic, sizeof(topic), "homeassistant/sensor/deye-bridge/solar_power/config");
            SendIfConnected(topic, payload, true);
        }

        // Controls: numbers, switches, selects
        for (size_t i = 0; i < DeyeRegisters::kControlCount; ++i)
        {
            const DeyeRegisters::ControlEntity &e = DeyeRegisters::kControls[i];
            const char *domain = e.isSelect ? "select" : (e.isSwitch ? "switch" : "number");
            char stateTopic[72];
            char commandTopic[72];
            char defId[56];
            snprintf(stateTopic, sizeof(stateTopic), "%ssensor/%s", mBase, e.key);
            snprintf(commandTopic, sizeof(commandTopic), "%sset/%s", mBase, e.key);
            snprintf(defId, sizeof(defId), "%s.deye_%s", domain, e.key);

            int n;
            if (e.isSwitch)
            {
                n = snprintf(payload, sizeof(payload),
                    "{\"def_ent_id\":\"%s\",\"name\":\"%s\",\"unique_id\":\"deye-bridge_%s\","
                    "\"state_topic\":\"%s\",\"command_topic\":\"%s\","
                    "\"payload_on\":\"ON\",\"payload_off\":\"OFF\","
                    "\"availability_topic\":\"%sstatus\",",
                    defId, e.name, e.key, stateTopic, commandTopic, mBase);
            }
            else if (e.isSelect)
            {
                n = snprintf(payload, sizeof(payload),
                    "{\"def_ent_id\":\"%s\",\"name\":\"%s\",\"unique_id\":\"deye-bridge_%s\","
                    "\"state_topic\":\"%s\",\"command_topic\":\"%s\","
                    "\"options\":[",
                    defId, e.name, e.key, stateTopic, commandTopic);
                for (size_t o = 0; o < e.optionCount; ++o)
                {
                    n += snprintf(payload + n, sizeof(payload) - n, "%s\"%s\"",
                                  o ? "," : "", e.options[o].label);
                }
                n += snprintf(payload + n, sizeof(payload) - n, "],"
                    "\"availability_topic\":\"%sstatus\",", mBase);
            }
            else
            {
                n = snprintf(payload, sizeof(payload),
                    "{\"def_ent_id\":\"%s\",\"name\":\"%s\",\"unique_id\":\"deye-bridge_%s\","
                    "\"state_topic\":\"%s\",\"command_topic\":\"%s\","
                    "\"min\":%.0f,\"max\":%.0f,\"step\":%.0f,\"mode\":\"box\","
                    "\"availability_topic\":\"%sstatus\",",
                    defId, e.name, e.key, stateTopic, commandTopic,
                    e.minValue, e.maxValue, e.step, mBase);
                if (e.unit)
                {
                    n += snprintf(payload + n, sizeof(payload) - n, "\"unit_of_measurement\":\"%s\",", e.unit);
                }
            }
            if (e.icon)
            {
                n += snprintf(payload + n, sizeof(payload) - n, "\"icon\":\"%s\",", e.icon);
            }
            snprintf(payload + n, sizeof(payload) - n, "%s}", device);

            snprintf(topic, sizeof(topic), "homeassistant/%s/deye-bridge/%s/config", domain, e.key);
            SendIfConnected(topic, payload, true);
        }

        AdvertiseVictronDiscovery();
        AdvertiseDalyDiscovery();

        Log::info("MQTT: Home Assistant discovery published (%u sensors, %u binaries, %u controls)",
                  static_cast<unsigned>(DeyeRegisters::kSensorCount + 2 + DeyeRegisters::kTimeSlotCount),
                  static_cast<unsigned>(DeyeRegisters::kBinaryCount),
                  static_cast<unsigned>(DeyeRegisters::kControlCount));

        // Clear retained discovery topics left behind by entity renames, so no
        // ghost entities survive on the broker
        const char *legacyTopics[] = {
            "homeassistant/sensor/deye-bridge/pv_total_power/config",
            "homeassistant/sensor/deye-bridge/ct_power/config",
            "homeassistant/binary_sensor/deye-bridge/grid_connected/config",
            "homeassistant/switch/deye-bridge/solar_sell/config",
            "homeassistant/switch/deye-bridge/time_of_use/config",
            "homeassistant/switch/deye-bridge/grid_charge_time1/config",
            "homeassistant/switch/deye-bridge/grid_charge_time2/config",
            "homeassistant/switch/deye-bridge/grid_charge_time3/config",
            "homeassistant/switch/deye-bridge/grid_charge_time4/config",
            "homeassistant/switch/deye-bridge/grid_charge_time5/config",
            "homeassistant/switch/deye-bridge/grid_charge_time6/config",
            "homeassistant/number/deye-bridge/grid_charge_current/config",
        };
        for (size_t i = 0; i < sizeof(legacyTopics) / sizeof(legacyTopics[0]); ++i)
        {
            SendIfConnected(legacyTopics[i], "", true);
        }
    }

    void MqttClient::FormatValue(const DeyeRegisters::SensorEntity &entity, char *out, size_t size) const
    {
        const float value = EntityValue(entity, *mCache);
        snprintf(out, size, "%.*f", EntityDecimals(entity), value);
    }

    void MqttClient::PublishValues()
    {
        char topic[72];
        char value[24];

        for (size_t i = 0; i < DeyeRegisters::kSensorCount; ++i)
        {
            const DeyeRegisters::SensorEntity &e = DeyeRegisters::kSensors[i];
            if (!mCache->IsValid(e.address))
            {
                continue;
            }
            FormatValue(e, value, sizeof(value));
            snprintf(topic, sizeof(topic), "%ssensor/%s", mBase, e.key);
            SendIfConnected(topic, value, false);
        }

        // Binary sensors
        for (size_t i = 0; i < DeyeRegisters::kBinaryCount; ++i)
        {
            const DeyeRegisters::BinaryEntity &e = DeyeRegisters::kBinaries[i];
            if (!mCache->IsValid(e.address))
            {
                continue;
            }
            snprintf(topic, sizeof(topic), "%ssensor/%s", mBase, e.key);
            SendIfConnected(topic, mCache->Get(e.address) != 0 ? "ON" : "OFF", false);
        }

        // Overall state as text
        if (mCache->IsValid(500))
        {
            snprintf(topic, sizeof(topic), "%ssensor/overall_state", mBase);
            SendIfConnected(topic, DeyeRegisters::OverallStateName(mCache->Get(500)), false);
        }

        // Computed time slots (HH:MM from raw HHMM)
        for (size_t i = 0; i < DeyeRegisters::kTimeSlotCount; ++i)
        {
            const DeyeRegisters::TextEntity &e = DeyeRegisters::kTimeSlots[i];
            if (!mCache->IsValid(e.address))
            {
                continue;
            }
            const uint16_t raw = mCache->Get(e.address);
            snprintf(value, sizeof(value), "%02u:%02u",
                     static_cast<unsigned>(raw / 100), static_cast<unsigned>(raw % 100));
            snprintf(topic, sizeof(topic), "%ssensor/%s", mBase, e.key);
            SendIfConnected(topic, value, false);
        }

        // Computed total PV power (raw register values, W)
        if (mCache->IsValid(672))
        {
            const int32_t total = static_cast<int32_t>(mCache->Get(672)) +
                                  mCache->Get(673) + mCache->Get(674) + mCache->Get(675);
            snprintf(value, sizeof(value), "%ld", static_cast<long>(total));
            snprintf(topic, sizeof(topic), "%ssensor/solar_power", mBase);
            SendIfConnected(topic, value, false);
        }

        // Control entity states
        for (size_t i = 0; i < DeyeRegisters::kControlCount; ++i)
        {
            const DeyeRegisters::ControlEntity &e = DeyeRegisters::kControls[i];
            if (!mCache->IsValid(e.address))
            {
                continue;
            }
            snprintf(topic, sizeof(topic), "%ssensor/%s", mBase, e.key);
            const uint16_t raw = mCache->Get(e.address);

            if (e.isSwitch)
            {
                const bool on = (raw & e.clearMask) == (e.onValue & e.clearMask);
                SendIfConnected(topic, on ? "ON" : "OFF", false);
            }
            else if (e.isSelect)
            {
                const char *label = "unknown";
                for (size_t o = 0; o < e.optionCount; ++o)
                {
                    if (e.options[o].value == raw)
                    {
                        label = e.options[o].label;
                        break;
                    }
                }
                SendIfConnected(topic, label, false);
            }
            else
            {
                const float engineeringValue = (e.isSigned
                    ? static_cast<float>(static_cast<int16_t>(raw))
                    : static_cast<float>(raw)) * e.scale;
                snprintf(value, sizeof(value), "%.0f", engineeringValue);
                SendIfConnected(topic, value, false);
            }
        }

        // Compact JSON state for non-HA consumers
        static char json[4096];
        BuildStateJson(*mCache, json, sizeof(json));

        snprintf(topic, sizeof(topic), "%sstate", mBase);
        SendIfConnected(topic, json, false);

        PublishVictronValues();
        PublishDalyValues();
        PublishHeaterState();
    }

    void MqttClient::VictronDataCallback(const VictronDevice *device)
    {
        if (sVictronCallbackClient)
        {
            sVictronCallbackClient->HandleVictronData(device);
        }
    }

    void MqttClient::HandleVictronData(const VictronDevice *device)
    {
        if (device->deviceType != DEVICE_TYPE_SOLAR_CHARGER || !device->dataValid)
        {
            return;
        }

        portENTER_CRITICAL(&mVictronMux);
        mVictronSample.batteryVoltage = device->solar.batteryVoltage;
        mVictronSample.batteryCurrent = device->solar.batteryCurrent;
        mVictronSample.panelPower = device->solar.panelPower;
        mVictronSample.yieldToday = device->solar.yieldToday;
        mVictronSample.chargeState = device->solar.chargeState;
        mVictronSample.rssi = device->rssi;
        mVictronSample.lastUpdate = device->lastUpdate;
        mVictronSample.valid = true;
        portEXIT_CRITICAL(&mVictronMux);
    }

    void MqttClient::UpdateVictronEnergy()
    {
        VictronSample sample;
        portENTER_CRITICAL(&mVictronMux);
        sample = mVictronSample;
        portEXIT_CRITICAL(&mVictronMux);

        if (!sample.valid)
        {
            return;
        }
        if (sample.lastUpdate == mLastProcessedVictronUpdate)
        {
            SaveVictronEnergy(false);
            return;
        }
        mLastProcessedVictronUpdate = sample.lastUpdate;

        if (!mVictronEnergy.hasBaseline)
        {
            mVictronEnergy.totalYieldWh = sample.yieldToday;
            mVictronEnergy.lastYieldToday = sample.yieldToday;
            mVictronEnergy.hasBaseline = 1;
            mVictronEnergyDirty = true;
            SaveVictronEnergy(true);
            return;
        }

        if (sample.yieldToday < mVictronEnergy.lastYieldToday)
        {
            mVictronEnergy.totalYieldWh += sample.yieldToday;
            mVictronEnergy.lastYieldToday = sample.yieldToday;
            mVictronEnergyDirty = true;
            SaveVictronEnergy(true);
            return;
        }

        const uint16_t delta = sample.yieldToday - mVictronEnergy.lastYieldToday;
        if (delta != 0)
        {
            mVictronEnergy.totalYieldWh += delta;
            mVictronEnergy.lastYieldToday = sample.yieldToday;
            mVictronEnergyDirty = true;
            SaveVictronEnergy(false);
        }
    }

    void MqttClient::SaveVictronEnergy(bool force)
    {
        if (!mVictronPreferencesReady || !mVictronEnergyDirty)
        {
            return;
        }

        const uint32_t now = millis();
        if (!force && now - mLastVictronEnergySaveMs < VictronEnergySaveIntervalMs)
        {
            return;
        }

        mVictronEnergy.magic = VictronEnergyMagic;
        snprintf(mVictronEnergy.mac, sizeof(mVictronEnergy.mac), "%s", mVictronMac);
        if (mVictronPreferences.putBytes("energy", &mVictronEnergy, sizeof(mVictronEnergy)) !=
            sizeof(mVictronEnergy))
        {
            Log::error("Victron: failed to persist total energy counter");
        }
        else
        {
            mVictronEnergyDirty = false;
        }
        mLastVictronEnergySaveMs = now;
    }

    void MqttClient::AdvertiseVictronDiscovery()
    {
        if (!mVictronConfigured)
        {
            return;
        }

        struct Entity
        {
            const char *key;
            const char *name;
            const char *unit;
            const char *deviceClass;
            const char *stateClass;
            const char *valueTemplate;
            const char *entityCategory;
        };
        static const Entity entities[] = {
            {"battery_voltage", "Battery Voltage", "V", "voltage", "measurement", "{{ value_json.batteryVoltage }}", nullptr},
            {"battery_current", "Battery Current", "A", "current", "measurement", "{{ value_json.batteryCurrent }}", nullptr},
            {"panel_power", "Panel Power", "W", "power", "measurement", "{{ value_json.panelPower }}", nullptr},
            {"yield_today", "Yield Today", "Wh", "energy", "total", "{{ value_json.yieldToday }}", nullptr},
            {"yield_total", "Total Yield", "kWh", "energy", "total_increasing", "{{ value_json.yieldTotalKwh }}", nullptr},
            {"charge_state", "Charge State", nullptr, nullptr, nullptr, "{{ value_json.chargeState }}", "diagnostic"},
        };

        char stateTopic[80];
        snprintf(stateTopic, sizeof(stateTopic), "%svictron/%s", mBase, mVictronMac);
        char topic[120];
        char payload[700];

        for (size_t i = 0; i < sizeof(entities) / sizeof(entities[0]); ++i)
        {
            const Entity &e = entities[i];
            char uniqueId[72];
            snprintf(uniqueId, sizeof(uniqueId), "deye-bridge-victron_%s_%s", mVictronMac, e.key);

            int n = snprintf(payload, sizeof(payload),
                "{\"def_ent_id\":\"sensor.victron_%s_%s\","
                "\"name\":\"Victron %s\",\"unique_id\":\"%s\","
                "\"state_topic\":\"%s\",\"availability_topic\":\"%sstatus\","
                "\"value_template\":\"%s\",",
                mVictronMac, e.key, e.name, uniqueId, stateTopic, mBase, e.valueTemplate);
            if (e.unit)
            {
                n += snprintf(payload + n, sizeof(payload) - n,
                              "\"unit_of_measurement\":\"%s\",", e.unit);
            }
            if (e.deviceClass)
            {
                n += snprintf(payload + n, sizeof(payload) - n,
                              "\"device_class\":\"%s\",", e.deviceClass);
            }
            if (e.stateClass)
            {
                n += snprintf(payload + n, sizeof(payload) - n,
                              "\"state_class\":\"%s\",", e.stateClass);
            }
            if (e.entityCategory)
            {
                n += snprintf(payload + n, sizeof(payload) - n,
                              "\"entity_category\":\"%s\",", e.entityCategory);
            }
            snprintf(payload + n, sizeof(payload) - n,
                "\"device\":{\"identifiers\":[\"deye-bridge-victron-%s\"],"
                "\"name\":\"Victron Solar Charger\",\"manufacturer\":\"Victron Energy\","
                "\"model\":\"Solar Charger (BLE)\",\"sw_version\":\"" FIRMWARE_VERSION "\"}}",
                mVictronMac);

            snprintf(topic, sizeof(topic),
                     "homeassistant/sensor/deye-bridge-victron/%s_%s/config",
                     mVictronMac, e.key);
            SendIfConnected(topic, payload, true);
        }
    }

    void MqttClient::PublishVictronValues()
    {
        if (!mVictronConfigured)
        {
            return;
        }

        VictronSample sample;
        portENTER_CRITICAL(&mVictronMux);
        sample = mVictronSample;
        portEXIT_CRITICAL(&mVictronMux);
        if (!sample.valid)
        {
            return;
        }

        static const char *ChargeStates[] = {
            "Off", "Low Power", "Fault", "Bulk", "Absorption", "Float",
            "Storage", "Equalize", "Unknown", "Inverting", "Unknown",
            "Power Supply",
        };
        const char *chargeState = sample.chargeState < sizeof(ChargeStates) / sizeof(ChargeStates[0])
            ? ChargeStates[sample.chargeState]
            : (sample.chargeState == CHARGER_EXTERNAL_CONTROL ? "External Control" : "Unknown");

        char topic[80];
        char payload[288];
        snprintf(topic, sizeof(topic), "%svictron/%s", mBase, mVictronMac);
        snprintf(payload, sizeof(payload),
            "{\"name\":\"Victron Solar Charger\",\"mac\":\"%s\",\"rssi\":%d,"
            "\"batteryVoltage\":%.2f,\"batteryCurrent\":%.2f,\"panelPower\":%.0f,"
            "\"chargeState\":\"%s\",\"yieldToday\":%u,\"yieldTotalKwh\":%.3f}",
            mVictronMac, sample.rssi, sample.batteryVoltage, sample.batteryCurrent,
            sample.panelPower, chargeState, static_cast<unsigned>(sample.yieldToday),
            static_cast<double>(mVictronEnergy.totalYieldWh) / 1000.0);
        SendIfConnected(topic, payload, true);
    }

    void MqttClient::AdvertiseDalyDiscovery()
    {
        if ((!mDalyConfigured || !mDaly) && !mHeaterConfigured)
        {
            return;
        }

        struct Entity
        {
            const char *key;
            const char *name;
            const char *unit;
            const char *deviceClass;
            const char *stateClass;
            const char *valueTemplate;
            const char *entityCategory;
        };
        static const Entity sensors[] = {
            {"pack_voltage", "Pack Voltage", "V", "voltage", "measurement", "{{ value_json.packVoltage }}", nullptr},
            {"pack_current", "Pack Current", "A", "current", "measurement", "{{ value_json.packCurrent }}", nullptr},
            {"power", "Power", "W", "power", "measurement", "{{ value_json.power }}", nullptr},
            {"soc", "State of Charge", "%", "battery", "measurement", "{{ value_json.packSOC }}", nullptr},
            {"remaining_capacity", "Remaining Capacity", "Ah", nullptr, "measurement", "{{ value_json.resCapacityAh }}", nullptr},
            {"max_cell_voltage", "Maximum Cell Voltage", "V", "voltage", "measurement", "{{ value_json.maxCellVoltage }}", nullptr},
            {"min_cell_voltage", "Minimum Cell Voltage", "V", "voltage", "measurement", "{{ value_json.minCellVoltage }}", nullptr},
            {"cell_voltage_difference", "Cell Voltage Difference", "mV", nullptr, "measurement", "{{ value_json.cellDiff }}", nullptr},
            {"max_cell_number", "Maximum Cell Number", nullptr, nullptr, nullptr, "{{ value_json.maxCellNumber }}", "diagnostic"},
            {"min_cell_number", "Minimum Cell Number", nullptr, nullptr, nullptr, "{{ value_json.minCellNumber }}", "diagnostic"},
            {"temperature", "Temperature", "\xC2\xB0" "C", "temperature", "measurement", "{{ value_json.tempAverage }}", nullptr},
            {"cycles", "Cycles", nullptr, nullptr, "total_increasing", "{{ value_json.bmsCycles }}", nullptr},
            {"cell_count", "Cell Count", nullptr, nullptr, nullptr, "{{ value_json.numberOfCells }}", "diagnostic"},
            {"temperature_sensor_count", "Temperature Sensor Count", nullptr, nullptr, nullptr, "{{ value_json.numOfTempSensors }}", "diagnostic"},
            {"heartbeat", "BMS Heartbeat", nullptr, nullptr, nullptr, "{{ value_json.bmsHeartBeat }}", "diagnostic"},
            {"charge_discharge_status", "Charge / Discharge Status", nullptr, nullptr, nullptr, "{{ value_json.chargeDischargeStatus }}", "diagnostic"},
            {"failure_codes", "Failure Codes", nullptr, nullptr, nullptr, "{{ value_json.failureCodes }}", "diagnostic"},
        };
        static const Entity binarySensors[] = {
            {"connected", "Connected", nullptr, nullptr, nullptr, "connectionState", "diagnostic"},
            {"charge_fet", "Charge FET", nullptr, nullptr, nullptr, "chargeFetState", nullptr},
            {"discharge_fet", "Discharge FET", nullptr, nullptr, nullptr, "disChargeFetState", nullptr},
            {"charging", "Charging", nullptr, nullptr, nullptr, "chargeState", nullptr},
            {"load", "Load", nullptr, nullptr, nullptr, "loadState", nullptr},
            {"cell_balancing", "Cell Balancing", nullptr, nullptr, nullptr, "cellBalanceActive", nullptr},
        };

        char stateTopic[80];
        snprintf(stateTopic, sizeof(stateTopic), "%sbms", mBase);
        char topic[128];
        char payload[700];
        if (mDalyConfigured && mDaly)
        {
            for (size_t i = 0; i < sizeof(sensors) / sizeof(sensors[0]); ++i)
            {
                const Entity &e = sensors[i];
                int n = snprintf(payload, sizeof(payload),
                    "{\"name\":\"%s\",\"unique_id\":\"deye-bridge-daly_%s\","
                    "\"state_topic\":\"%s\",\"availability_topic\":\"%sstatus\","
                    "\"value_template\":\"%s\",",
                    e.name, e.key, stateTopic, mBase, e.valueTemplate);
                if (e.unit)
                {
                    n += snprintf(payload + n, sizeof(payload) - n,
                                  "\"unit_of_measurement\":\"%s\",", e.unit);
                }
                if (e.deviceClass)
                {
                    n += snprintf(payload + n, sizeof(payload) - n,
                                  "\"device_class\":\"%s\",", e.deviceClass);
                }
                if (e.stateClass)
                {
                    n += snprintf(payload + n, sizeof(payload) - n,
                                  "\"state_class\":\"%s\",", e.stateClass);
                }
                if (e.entityCategory)
                {
                    n += snprintf(payload + n, sizeof(payload) - n,
                                  "\"entity_category\":\"%s\",", e.entityCategory);
                }
                snprintf(payload + n, sizeof(payload) - n,
                    "\"device\":{\"identifiers\":[\"deye-bridge-daly\"],"
                    "\"name\":\"Daly BMS\",\"manufacturer\":\"Daly\",\"model\":\"BMS\"}}");
                snprintf(topic, sizeof(topic),
                         "homeassistant/sensor/deye-bridge-daly/%s/config", e.key);
                SendIfConnected(topic, payload, true);
            }

            for (size_t i = 0; i < sizeof(binarySensors) / sizeof(binarySensors[0]); ++i)
            {
                const Entity &e = binarySensors[i];
                snprintf(payload, sizeof(payload),
                    "{\"name\":\"%s\",\"unique_id\":\"deye-bridge-daly_%s\","
                    "\"state_topic\":\"%s\",\"availability_topic\":\"%sstatus\","
                    "\"value_template\":\"{{ 'ON' if value_json.%s else 'OFF' }}\","
                    "\"payload_on\":\"ON\",\"payload_off\":\"OFF\",",
                    e.name, e.key, stateTopic, mBase, e.valueTemplate);
                if (e.entityCategory)
                {
                    const size_t used = strlen(payload);
                    snprintf(payload + used, sizeof(payload) - used,
                             "\"entity_category\":\"%s\",", e.entityCategory);
                }
                const size_t used = strlen(payload);
                snprintf(payload + used, sizeof(payload) - used,
                    "\"device\":{\"identifiers\":[\"deye-bridge-daly\"],"
                    "\"name\":\"Daly BMS\",\"manufacturer\":\"Daly\",\"model\":\"BMS\"}}");
                snprintf(topic, sizeof(topic),
                         "homeassistant/binary_sensor/deye-bridge-daly/%s/config", e.key);
                SendIfConnected(topic, payload, true);
            }

            struct SwitchEntity
            {
                const char *key;
                const char *name;
                const char *valueTemplate;
            };
            static const SwitchEntity switches[] = {
                {"charge_fet", "Charge MOSFET", "chargeFetState"},
                {"discharge_fet", "Discharge MOSFET", "disChargeFetState"},
            };
            for (size_t i = 0; i < sizeof(switches) / sizeof(switches[0]); ++i)
            {
                const SwitchEntity &e = switches[i];
                char commandTopic[80];
                snprintf(commandTopic, sizeof(commandTopic), "%sbms/set/%s", mBase, e.key);
                snprintf(payload, sizeof(payload),
                    "{\"name\":\"%s\",\"unique_id\":\"deye-bridge-daly_%s\","
                    "\"state_topic\":\"%s\",\"availability_topic\":\"%sstatus\","
                    "\"value_template\":\"{{ 'ON' if value_json.%s else 'OFF' }}\","
                    "\"command_topic\":\"%s\",\"payload_on\":\"ON\",\"payload_off\":\"OFF\","
                    "\"device\":{\"identifiers\":[\"deye-bridge-daly\"],"
                    "\"name\":\"Daly BMS\",\"manufacturer\":\"Daly\",\"model\":\"BMS\"}}",
                    e.name, e.key, stateTopic, mBase, e.valueTemplate, commandTopic);
                snprintf(topic, sizeof(topic),
                         "homeassistant/switch/deye-bridge-daly/%s/config", e.key);
                SendIfConnected(topic, payload, true);
            }

            const unsigned int cellCount = mDalyDataReady
                ? (mDaly->get.numberOfCells > 48 ? 48 : mDaly->get.numberOfCells)
                : 0;
            const unsigned int tempCount = mDalyDataReady
                ? (mDaly->get.numOfTempSensors > 16 ? 16 : mDaly->get.numOfTempSensors)
                : 0;
            for (unsigned int i = 0; i < cellCount; ++i)
            {
                char key[32];
                char name[32];
                snprintf(key, sizeof(key), "cell_voltage_%u", i + 1);
                snprintf(name, sizeof(name), "Cell %u Voltage", i + 1);
                snprintf(payload, sizeof(payload),
                    "{\"name\":\"%s\",\"unique_id\":\"deye-bridge-daly_%s\","
                    "\"state_topic\":\"%s\",\"availability_topic\":\"%sstatus\","
                    "\"value_template\":\"{{ value_json.%s }}\","
                    "\"unit_of_measurement\":\"V\",\"device_class\":\"voltage\","
                    "\"state_class\":\"measurement\","
                    "\"device\":{\"identifiers\":[\"deye-bridge-daly\"],"
                    "\"name\":\"Daly BMS\",\"manufacturer\":\"Daly\",\"model\":\"BMS\"}}",
                    name, key, stateTopic, mBase, key);
                snprintf(topic, sizeof(topic),
                         "homeassistant/sensor/deye-bridge-daly/%s/config", key);
                SendIfConnected(topic, payload, true);

                snprintf(key, sizeof(key), "cell_balance_%u", i + 1);
                snprintf(name, sizeof(name), "Cell %u Balancing", i + 1);
                snprintf(payload, sizeof(payload),
                    "{\"name\":\"%s\",\"unique_id\":\"deye-bridge-daly_%s\","
                    "\"state_topic\":\"%s\",\"availability_topic\":\"%sstatus\","
                    "\"value_template\":\"{{ 'ON' if value_json.%s else 'OFF' }}\","
                    "\"payload_on\":\"ON\",\"payload_off\":\"OFF\","
                    "\"device\":{\"identifiers\":[\"deye-bridge-daly\"],"
                    "\"name\":\"Daly BMS\",\"manufacturer\":\"Daly\",\"model\":\"BMS\"}}",
                    name, key, stateTopic, mBase, key);
                snprintf(topic, sizeof(topic),
                         "homeassistant/binary_sensor/deye-bridge-daly/%s/config", key);
                SendIfConnected(topic, payload, true);
            }
            for (unsigned int i = 0; i < tempCount; ++i)
            {
                char key[32];
                char name[32];
                snprintf(key, sizeof(key), "cell_temperature_%u", i + 1);
                snprintf(name, sizeof(name), "Cell Temperature %u", i + 1);
                snprintf(payload, sizeof(payload),
                    "{\"name\":\"%s\",\"unique_id\":\"deye-bridge-daly_%s\","
                    "\"state_topic\":\"%s\",\"availability_topic\":\"%sstatus\","
                    "\"value_template\":\"{{ value_json.%s }}\","
                    "\"unit_of_measurement\":\"\xC2\xB0" "C\",\"device_class\":\"temperature\","
                    "\"state_class\":\"measurement\","
                    "\"device\":{\"identifiers\":[\"deye-bridge-daly\"],"
                    "\"name\":\"Daly BMS\",\"manufacturer\":\"Daly\",\"model\":\"BMS\"}}",
                    name, key, stateTopic, mBase, key);
                snprintf(topic, sizeof(topic),
                         "homeassistant/sensor/deye-bridge-daly/%s/config", key);
                SendIfConnected(topic, payload, true);
            }

            if (mDalyDataReady)
            {
                for (unsigned int i = cellCount; i < mDalyDiscoveredCells; ++i)
                {
                    char key[32];
                    snprintf(key, sizeof(key), "cell_voltage_%u/config", i + 1);
                    snprintf(topic, sizeof(topic), "homeassistant/sensor/deye-bridge-daly/%s", key);
                    SendIfConnected(topic, "", true);
                    snprintf(key, sizeof(key), "cell_balance_%u/config", i + 1);
                    snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/deye-bridge-daly/%s", key);
                    SendIfConnected(topic, "", true);
                }
                for (unsigned int i = tempCount; i < mDalyDiscoveredTemps; ++i)
                {
                    char key[32];
                    snprintf(key, sizeof(key), "cell_temperature_%u/config", i + 1);
                    snprintf(topic, sizeof(topic), "homeassistant/sensor/deye-bridge-daly/%s", key);
                    SendIfConnected(topic, "", true);
                }
                mDalyDiscoveredCells = static_cast<uint8_t>(cellCount);
                mDalyDiscoveredTemps = static_cast<uint8_t>(tempCount);
            }
        }

        if (mHeaterConfigured)
        {
            char heaterStateTopic[96];
            char heaterCommandTopic[96];
            snprintf(heaterStateTopic, sizeof(heaterStateTopic), "%sbms/heater/state", mBase);
            snprintf(heaterCommandTopic, sizeof(heaterCommandTopic), "%sbms/set/heater", mBase);
            snprintf(payload, sizeof(payload),
                "{\"name\":\"Akkuheizung\",\"unique_id\":\"deye-bridge-daly_heater\","
                "\"state_topic\":\"%s\",\"command_topic\":\"%s\","
                "\"availability_topic\":\"%sstatus\","
                "\"payload_on\":\"ON\",\"payload_off\":\"OFF\","
                "\"device\":{\"identifiers\":[\"deye-bridge-daly\"],"
                "\"name\":\"Daly BMS\",\"manufacturer\":\"Daly\",\"model\":\"BMS\"}}",
                heaterStateTopic, heaterCommandTopic, mBase);
            snprintf(topic, sizeof(topic),
                     "homeassistant/switch/deye-bridge-daly/heater/config");
            SendIfConnected(topic, payload, true);
        }
        else
        {
            SendIfConnected("homeassistant/switch/deye-bridge-daly/heater/config", "", true);
        }
    }

    void MqttClient::PublishDalyValues()
    {
        if (!mDalyConfigured || !mDaly || !mDalyDataReady)
        {
            return;
        }
        const uint8_t cellCount = static_cast<uint8_t>(
            mDaly->get.numberOfCells > 48 ? 48 : mDaly->get.numberOfCells);
        const uint8_t tempCount = static_cast<uint8_t>(
            mDaly->get.numOfTempSensors > 16 ? 16 : mDaly->get.numOfTempSensors);
        if (cellCount != mDalyDiscoveredCells || tempCount != mDalyDiscoveredTemps)
        {
            AdvertiseDalyDiscovery();
        }

        char topic[80];
        snprintf(topic, sizeof(topic), "%sbms", mBase);
        SendIfConnected(topic, mDalyPayload, true);
    }

    void MqttClient::HandleCommand(char *topic, byte *payload, unsigned int length)
    {
        const size_t baseLen = strlen(mBase);
        const char *bmsSetPrefix = "bms/set/";
        if (strncmp(topic, mBase, baseLen) == 0 &&
            strncmp(topic + baseLen, bmsSetPrefix, strlen(bmsSetPrefix)) == 0)
        {
            const char *key = topic + baseLen + strlen(bmsSetPrefix);
            char payloadText[48];
            const size_t copyLength = length < sizeof(payloadText) - 1 ? length : sizeof(payloadText) - 1;
            memcpy(payloadText, payload, copyLength);
            payloadText[copyLength] = '\0';

            if (strcmp(key, "heater") == 0)
            {
                if (!mHeaterConfigured)
                {
                    Log::warn("MQTT: heater command received but no heater GPIO is configured");
                    return;
                }

                bool enabled;
                if (strcmp(payloadText, "ON") == 0 || strcmp(payloadText, "on") == 0 ||
                    strcmp(payloadText, "1") == 0 || strcmp(payloadText, "true") == 0)
                {
                    enabled = true;
                }
                else if (strcmp(payloadText, "OFF") == 0 || strcmp(payloadText, "off") == 0 ||
                         strcmp(payloadText, "0") == 0 || strcmp(payloadText, "false") == 0)
                {
                    enabled = false;
                }
                else
                {
                    Log::warn("MQTT: invalid heater command '%s'", payloadText);
                    return;
                }

                SetHeaterOutput(enabled);
                Log::info("MQTT: battery heater set to %s", enabled ? "ON" : "OFF");
                PublishHeaterState();
                return;
            }

            if (!mDalyConfigured || !mDaly)
            {
                Log::warn("MQTT: Daly control requested but Daly is not configured");
                return;
            }

            const bool on = strcmp(payloadText, "ON") == 0 ||
                            strcmp(payloadText, "on") == 0 ||
                            strcmp(payloadText, "1") == 0 ||
                            strcmp(payloadText, "true") == 0;
            bool success = false;
            if (strcmp(key, "charge_fet") == 0)
            {
                success = mDaly->setChargeMOS(on);
                if (success)
                {
                    mDaly->get.chargeFetState = on;
                }
            }
            else if (strcmp(key, "discharge_fet") == 0)
            {
                success = mDaly->setDischargeMOS(on);
                if (success)
                {
                    mDaly->get.disChargeFetState = on;
                }
            }
            else
            {
                Log::warn("MQTT: unknown Daly control key '%s'", key);
                return;
            }

            if (!success)
            {
                Log::error("MQTT: Daly %s switch command failed", key);
                return;
            }

            Log::info("MQTT: Daly %s set to %s", key, on ? "ON" : "OFF");
            CaptureDalyState();
            char stateTopic[80];
            snprintf(stateTopic, sizeof(stateTopic), "%sbms", mBase);
            if (mDalyDataReady)
            {
                SendIfConnected(stateTopic, mDalyPayload, true);
            }
            return;
        }

        // Topic layout: <base>set/<key>
        if (strncmp(topic, mBase, baseLen) != 0 ||
            strncmp(topic + baseLen, "set/", 4) != 0)
        {
            return;
        }
        const char *keyStart = topic + baseLen + 4;

        char key[40];
        size_t keyLength = strlen(keyStart);
        if (keyLength >= sizeof(key))
        {
            keyLength = sizeof(key) - 1;
        }
        memcpy(key, keyStart, keyLength);
        key[keyLength] = '\0';

        char payloadText[48];
        const size_t copyLength = length < sizeof(payloadText) - 1 ? length : sizeof(payloadText) - 1;
        memcpy(payloadText, payload, copyLength);
        payloadText[copyLength] = '\0';

        for (size_t i = 0; i < DeyeRegisters::kControlCount; ++i)
        {
            const DeyeRegisters::ControlEntity &e = DeyeRegisters::kControls[i];
            if (strcmp(key, e.key) != 0)
            {
                continue;
            }

            uint16_t raw;
            if (e.isSwitch)
            {
                const bool on = strcmp(payloadText, "ON") == 0 || strcmp(payloadText, "on") == 0 ||
                                strcmp(payloadText, "1") == 0 || strcmp(payloadText, "true") == 0;
                raw = on ? e.onValue : e.offValue;
            }
            else if (e.isSelect)
            {
                bool matched = false;
                raw = 0;
                for (size_t o = 0; o < e.optionCount; ++o)
                {
                    if (strcmp(payloadText, e.options[o].label) == 0)
                    {
                        raw = e.options[o].value;
                        matched = true;
                        break;
                    }
                }
                if (!matched)
                {
                    Log::warn("MQTT: unknown option '%s' for %s", payloadText, e.key);
                    return;
                }
            }
            else
            {
                const float value = atof(payloadText);
                const float clamped = value < e.minValue ? e.minValue : (value > e.maxValue ? e.maxValue : value);
                const int32_t scaled = static_cast<int32_t>(clamped / e.scale + (clamped < 0 ? -0.5f : 0.5f));
                raw = static_cast<uint16_t>(scaled);
            }

            if (!DeyeRegisters::IsWritable(e.address))
            {
                Log::warn("MQTT: register %u for %s is not writable", e.address, e.key);
                return;
            }
            if (mQueue->Push(e.address, raw, e.clearMask))
            {
                // Optimistic mirror, masked like the poller will apply it
                mCache->Poke(e.address,
                             static_cast<uint16_t>((mCache->Get(e.address) &
                                                    static_cast<uint16_t>(~e.clearMask)) |
                                                   (raw & e.clearMask)));
                Log::info("MQTT: queued write %s (reg %u) = %u (mask %04X)",
                          e.key, e.address, raw, e.clearMask);
            }
            else
            {
                Log::warn("MQTT: write queue full, dropped command for %s", e.key);
            }
            return;
        }

        Log::warn("MQTT: unknown command key '%s'", key);
    }

    void MqttClient::PublishDiscovery()
    {
        // Public helper: re-publish discovery after config changes (debug)
        if (mClient.connected())
        {
            AdvertiseDiscovery();
        }
    }
}
