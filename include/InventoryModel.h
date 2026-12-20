//
// Created by Alexander on 19.12.2026.
//

#ifndef TEST_TELNET_SSH_SOLUTION_INVENTORYMODEL_H
#define TEST_TELNET_SSH_SOLUTION_INVENTORYMODEL_H

#include <cstdint>
#include <string>

namespace net_inventory {

    using IdType = uint32_t;

// ============================================================================
// БЛОК 30. АДРЕСА И ВИЛАНЫ
// ============================================================================

// 30.40.20. Адреса сетей концентраторов
    struct NetAddressRecord {
        IdType id;                      // PK (IDNetIPAddress)
        uint32_t net_ip;                // NetIPAddress (host byte order)
        uint32_t mask;                  // NetIPMask (host byte order)
    };

// 30.40.30. Адреса концентраторов
    struct IpAddressRecord {
        IdType id;                      // PK (IDIPAddress)
        uint32_t ip;                    // IPAddress (host byte order)
        IdType net_id;                  // FK -> NetAddressRecord::id (IDNetIPAddress)
    };

// 30.50.10. Виланы концентраторов
    struct VlanRecord {
        IdType id;                      // PK (IDVLAN)
        uint16_t vlan_tag;              // VLAN (1..4094)
    };

// 30.60.10. MAC-адреса концентраторов
    struct MacAddressRecord {
        IdType id;                      // PK (IDMACAddress)
        uint64_t mac;                   // MACAddress (младшие 48 бит)
    };

// ============================================================================
// БЛОК 40. ИНТЕРФЕЙСЫ
// ============================================================================

// 40.40.10. Адреса виланов концентраторов (SVI)
    struct VlanIpAddressRecord {
        IdType id;                      // PK (IDVLANIPAddress)
        IdType vlan_id;                 // FK -> VlanRecord::id (IDVLAN)
        IdType ip_address_id;           // FK -> IpAddressRecord::id (IDIPAddress)
    };

// 40.45.10. Режимы портов концентраторов
    struct PortModeRecord {
        IdType id;                      // PK (IDPortMode)
        std::string mode_name;          // PortModeName
    };

// --- 40.50. Физические порты ---

    struct PhysicalPortNameRecord {
        IdType id;                      // PK (IDPhysicalPortName)
        std::string name;               // PhysicalPortName
    };

    struct PhysicalPortRecord {
        IdType id;                      // PK (IDPhysicalPort)
        IdType name_id;                 // FK -> PhysicalPortNameRecord::id (IDPhysicalPortName)
    };

    struct PhysicalPortVlanRecord {
        IdType physical_port_id;        // PK, FK -> PhysicalPortRecord::id
        IdType vlan_id;                 // PK, FK -> VlanRecord::id
    };

    struct PhysicalPortIpAddressRecord {
        IdType physical_port_id;        // PK, FK -> PhysicalPortRecord::id
        IdType ip_address_id;           // PK, FK -> IpAddressRecord::id
    };

    struct PhysicalPortMacAddressRecord {
        IdType physical_port_id;        // PK, FK -> PhysicalPortRecord::id
        IdType mac_address_id;          // FK -> MacAddressRecord::id
    };

    struct PhysicalPortModeRecord {
        IdType physical_port_id;        // PK, FK -> PhysicalPortRecord::id
        IdType port_mode_id;            // FK -> PortModeRecord::id
    };

    struct PhysicalPortNativeVlanRecord {
        IdType physical_port_id;        // PK, FK -> PhysicalPortRecord::id
        IdType vlan_id;                 // PK, FK -> VlanRecord::id
    };

    struct PhysicalPortSubinterfaceRecord {
        IdType id;                      // PK (IDSubinterface)
        IdType physical_port_id;        // FK -> PhysicalPortRecord::id
        std::string subinterface_index; // SubinterfaceIndex (TEXT)
    };

    struct PhysicalPortSubinterfaceVlanRecord {
        IdType subinterface_id;         // PK, FK -> PhysicalPortSubinterfaceRecord::id
        IdType vlan_id;                 // PK, FK -> VlanRecord::id
    };

    struct PhysicalPortSubinterfaceIpAddressRecord {
        IdType subinterface_id;         // PK, FK -> PhysicalPortSubinterfaceRecord::id
        IdType ip_address_id;           // PK, FK -> IpAddressRecord::id
    };

// --- 40.60. Порт-ченналы ---

    struct PortChannelNameRecord {
        IdType id;                      // PK (IDPortChannelName)
        std::string name;               // PortChannelName
    };

    struct PortChannelRecord {
        IdType id;                      // PK (IDPortChannel)
        IdType name_id;                 // FK -> PortChannelNameRecord::id
    };

    struct PortChannelMemberRecord {
        IdType port_channel_id;         // PK, FK -> PortChannelRecord::id
        IdType physical_port_id;        // PK, FK -> PhysicalPortRecord::id
    };

    struct PortChannelVlanRecord {
        IdType port_channel_id;         // PK, FK -> PortChannelRecord::id
        IdType vlan_id;                 // PK, FK -> VlanRecord::id
    };

    struct PortChannelIpAddressRecord {
        IdType port_channel_id;         // PK, FK -> PortChannelRecord::id
        IdType ip_address_id;           // PK, FK -> IpAddressRecord::id
    };

    struct PortChannelMacAddressRecord {
        IdType port_channel_id;         // PK, FK -> PortChannelRecord::id
        IdType mac_address_id;          // FK -> MacAddressRecord::id
    };

    struct PortChannelModeRecord {
        IdType port_channel_id;         // PK, FK -> PortChannelRecord::id
        IdType port_mode_id;            // FK -> PortModeRecord::id
    };

    struct PortChannelNativeVlanRecord {
        IdType port_channel_id;         // PK, FK -> PortChannelRecord::id
        IdType vlan_id;                 // PK, FK -> VlanRecord::id
    };

    struct PortChannelSubinterfaceRecord {
        IdType id;                      // PK (IDSubinterface)
        IdType port_channel_id;         // FK -> PortChannelRecord::id
        std::string subinterface_index; // SubinterfaceIndex (TEXT)
    };

    struct PortChannelSubinterfaceVlanRecord {
        IdType subinterface_id;         // PK, FK -> PortChannelSubinterfaceRecord::id
        IdType vlan_id;                 // PK, FK -> VlanRecord::id
    };

    struct PortChannelSubinterfaceIpAddressRecord {
        IdType subinterface_id;         // PK, FK -> PortChannelSubinterfaceRecord::id
        IdType ip_address_id;           // PK, FK -> IpAddressRecord::id
    };

// ============================================================================
// БЛОК 50. КОНЦЕНТРАТОРЫ
// ============================================================================

// 50.40.10. Концентраторы
    struct ConcentratorRecord {
        IdType id;                      // PK (IDConcentrator)
        IdType mac_address_id;          // FK -> MacAddressRecord::id (IDMACAddress)
    };

// 50.40.20 - 50.40.40. Привязка интерфейсов к концентратору
    struct ConcentratorVlanIpRecord {
        IdType concentrator_id;         // PK, FK
        IdType vlan_ip_id;              // PK, FK
    };

    struct ConcentratorPhysicalPortRecord {
        IdType concentrator_id;         // PK, FK
        IdType physical_port_id;        // PK, FK
    };

    struct ConcentratorPortChannelRecord {
        IdType concentrator_id;         // PK, FK
        IdType port_channel_id;         // PK, FK
    };

// 50.40.60 - 50.40.70. Протоколы доступа
    struct AccessProtocolNameRecord {
        IdType id;                      // PK (IDProtocolName)
        std::string protocol_name;      // ProtocolName
    };

    struct ConcentratorAccessProtocolRecord {
        IdType concentrator_id;         // PK, FK
        IdType protocol_name_id;        // PK, FK
        uint16_t port_number;           // PortNumber
    };

// 50.40.80. Неуправляемые концентраторы
    struct UnmanagedConcentratorRecord {
        IdType concentrator_id;         // PK, FK
        std::string detection_reason;   // DetectionReason
    };

// 50.40.90 - 50.40.100. Учётные данные
    struct CredentialRecord {
        IdType id;                      // PK (IDCredential)
        std::string username;           // UserName
        std::string password;           // Password
    };

    struct ConcentratorCredentialRecord {
        IdType concentrator_id;         // PK, FK
        IdType credential_id;           // FK -> CredentialRecord::id
    };

// 50.40.110 - 50.40.180. Производители, модели, прошивки и команды
    struct VendorRecord {
        IdType id;                      // PK (IDVendor) — 1 = "Unknown"
        std::string name;               // Name
    };

// 50.40.115. Аутентификация по Telnet по умолчанию для производителя
    struct VendorDefaultTelnetAuthRecord {
        IdType vendor_id;               // PK, FK -> VendorRecord::id
        std::string user_prompt;        // UserPrompt
        std::string password_prompt;    // PasswordPrompt
        std::string auth_error;         // AuthenticationError
        std::string prompts;            // Prompts
    };

// 50.40.116. Начальные команды по умолчанию для производителя
    struct VendorDefaultInitialCommandsRecord {
        IdType vendor_id;               // PK, FK -> VendorRecord::id
        std::string prompts;            // Prompts
        std::string error;              // Error
        std::string pager_off;          // PagerOff
        std::string info;               // Info
        std::string config;             // Config
        std::string ping;               // Ping
        std::string fdb;                // FDB
    };

    struct ConcentratorVendorRecord {
        IdType concentrator_id;         // PK, FK
        IdType vendor_id;               // FK -> VendorRecord::id
    };

    struct ModelRecord {
        IdType id;                      // PK (IDModel) — 1 = "Unknown"
        std::string name;               // Name
    };

    struct ConcentratorModelRecord {
        IdType concentrator_id;         // PK, FK
        IdType model_id;                // FK -> ModelRecord::id
    };

    struct FirmwareRecord {
        IdType id;                      // PK (IDFirmware)
        IdType vendor_id;               // FK -> VendorRecord::id
        IdType model_id;                // FK -> ModelRecord::id
        std::string firmware_name;      // FirmwareName
        IdType previous_firmware_id;    // FK -> FirmwareRecord::id (== id, если первая в цепочке)
    };

    struct ConcentratorFirmwareRecord {
        IdType concentrator_id;         // PK, FK
        IdType firmware_id;             // FK -> FirmwareRecord::id
    };

// 50.40.170. Аутентификация по Telnet для прошивки
    struct FirmwareTelnetAuthRecord {
        IdType firmware_id;             // PK, FK -> FirmwareRecord::id
        std::string user_prompt;        // UserPrompt
        std::string password_prompt;    // PasswordPrompt
        std::string auth_error;         // AuthenticationError
        std::string prompts;            // Prompts
    };
// 50.40.180. Начальные команды для прошивки
    struct FirmwareInitialCommandsRecord {
        IdType firmware_id;             // PK, FK -> FirmwareRecord::id
        std::string prompts;            // Prompts
        std::string error;              // Error
        std::string pager_off;          // PagerOff
        std::string info;               // Info
        std::string config;             // Config
        std::string ping;               // Ping
        std::string fdb;                // FDB
    };
// 50.50.10. Стэки концентраторов
    struct ConcentratorStackRecord {
        IdType stack_id;                // PK (IDConcentratorStack)
        IdType concentrator_id;         // PK, FK -> ConcentratorRecord::id
    };
// ============================================================================
// БЛОК 60. ТОПОЛОГИЯ
// ============================================================================
// 60.10.10. Корень топологии
    struct TopologyRootRecord {
        IdType concentrator_id;         // PK, FK -> ConcentratorRecord::id
    };
// 60.50.10 - 60.50.30. Виртуальные порты
    struct VirtualPortRecord {
        IdType id;                      // PK (IDPort)
    };
    struct PhysicalPortVirtualMapRecord {
        IdType port_id;                 // PK, FK -> VirtualPortRecord::id
        IdType physical_port_id;        // FK (UNIQUE) -> PhysicalPortRecord::id
    };
    struct PortChannelVirtualMapRecord {
        IdType port_id;                 // PK, FK -> VirtualPortRecord::id
        IdType port_channel_id;         // FK (UNIQUE) -> PortChannelRecord::id
    };
// 60.60.10 - 60.60.40. Линки и ветви сети
    struct LinkRecord {
        IdType id;                      // PK (IDLink)
        IdType port_begin_id;           // FK -> VirtualPortRecord::id
        IdType port_end_id;             // FK -> VirtualPortRecord::id
    };
    struct LinkVlanRecord {
        IdType link_id;                 // PK, FK -> LinkRecord::id
        IdType vlan_id;                 // PK, FK -> VlanRecord::id
    };
    struct LinkNetIpRecord {
        IdType link_id;                 // PK, FK -> LinkRecord::id
        IdType net_ip_id;               // FK -> NetAddressRecord::id
    };
    struct NetBranchRecord {
        IdType branch_id;               // PK (IDBranch)
        IdType link_id;                 // PK, FK -> LinkRecord::id
    };
// ============================================================================
// БЛОК 70. КОЛЬЦА
// ============================================================================
// 70.50.20. Кольца сети
    struct RingBranchRecord {
        IdType ring_id;                 // PK (IDRing)
        IdType branch_id;               // PK, FK -> NetBranchRecord::id
    };

// ============================================================================
// ДОПОЛНЕНИЕ К БЛОКУ 40: НОРМАЛИЗАЦИЯ ИМЁН ПОРТОВ (40.10.10)
// ============================================================================

    struct PortNameNormalizationRecord {
        IdType id;                      // PK (IDRule)
        std::string raw_prefix;         // RawPrefix
        std::string canonical_prefix;   // CanonicalPrefix
    };

// ============================================================================
// ДОПОЛНЕНИЕ К БЛОКУ 50: ХРАНЕНИЕ КОНФИГУРАЦИЙ (50.45.10)
// ============================================================================

    struct ConcentratorConfigRecord {
        IdType id;                      // PK (IDConfig)
        IdType concentrator_id;         // FK -> ConcentratorRecord::id (IDConcentrator)
        std::string config_hash;        // ConfigHash
        std::string config_text;        // ConfigText
        int64_t created_at;             // CreatedAt (Unix timestamp)
    };

// ============================================================================
// БЛОК 80. АУДИТ И ДИАГНОСТИКА
// ============================================================================

// 80.10.10. Уровни критичности аудита
    struct AuditSeverityLevelRecord {
        IdType id;                      // PK (IDSeverity)
        std::string severity_name;      // SeverityName
    };

// 80.10.20. Типы нарушений аудита
    struct AuditIssueTypeRecord {
        IdType id;                      // PK (IDIssueType)
        IdType severity_id;             // FK -> AuditSeverityLevelRecord::id (IDSeverity)
        std::string issue_code;         // IssueCode
        std::string title;              // Title
    };

// 80.20.05. Типы объектов (для полиморфных ссылок)
    struct ObjectTypeRecord {
        IdType id;                      // PK (IDObjectType)
        std::string type_code;          // TypeCode
        std::string display_name;       // DisplayName
    };

// 80.20.10. Выявленные нарушения аудита
    struct AuditIdentifiedIssueRecord {
        IdType id;                      // PK (IDIssue)
        IdType issue_type_id;           // FK -> AuditIssueTypeRecord::id (IDIssueType)
        IdType object_type_id;          // FK -> ObjectTypeRecord::id (IDObjectType)
        IdType object_id;               // ObjectID (полиморфная ссылка по object_type_id)
        std::string details;            // Details
        int64_t detected_at;            // DetectedAt (Unix timestamp)
    };

// 80.30.10. Правила соответствия конфигураций (Compliance)
    struct ConfigComplianceRuleRecord {
        IdType id;                      // PK (IDRule)
        IdType vendor_id;               // FK -> VendorRecord::id (IDVendor)
        IdType severity_id;             // FK -> AuditSeverityLevelRecord::id (IDSeverity)
        std::string rule_name;          // RuleName
        std::string pattern_regex;      // PatternRegex
        bool must_exist;                // MustExist (true = должно быть, false = запрещено)
    };

} // namespace net_inventory

#endif //TEST_TELNET_SSH_SOLUTION_INVENTORYMODEL_H
