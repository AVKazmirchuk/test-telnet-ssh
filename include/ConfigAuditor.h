//
// Created by Alexander on 20.12.2026.
//

#ifndef TEST_TELNET_SSH_SOLUTION_CONFIGAUDITOR_H
#define TEST_TELNET_SSH_SOLUTION_CONFIGAUDITOR_H

#include "InventoryModel.h"
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace net_inventory {

// ============================================================================
// БЛОК 80. АУДИТ И ДИАГНОСТИКА
// ============================================================================

    enum class AuditSeverity : uint8_t {
        Info     = 1,
        Warning  = 2,
        Critical = 3
    };

    struct AuditWarningRecord {
        IdType id = 0;                  // PK (IDWarning)
        std::string issue_code;         // Код из AuditIssueTypesTable (например, "LINK_VLAN_MISMATCH")
        AuditSeverity severity;         // Уровень критичности
        std::string object_type;        // "Concentrator", "PhysicalPort", "PortChannel", "Link", "Subnet"
        IdType object_id = 0;           // ID проблемного объекта в его таблице
        std::string details;            // Подробное описание для администратора
        int64_t detected_at = 0;        // Unix timestamp
    };

// Накопитель предупреждений аудита (живёт в RAM во время прогона, затем пишется в SQLite)
    class AuditCollector {
    public:
        void add_warning(std::string issue_code,
                         AuditSeverity severity,
                         std::string object_type,
                         IdType object_id,
                         std::string details) {
            auto now = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();

            warnings_.push_back(AuditWarningRecord{
                    .id = static_cast<IdType>(warnings_.size() + 1),
                    .issue_code = std::move(issue_code),
                    .severity = severity,
                    .object_type = std::move(object_type),
                    .object_id = object_id,
                    .details = std::move(details),
                    .detected_at = now
            });
        }

        const std::vector<AuditWarningRecord>& warnings() const noexcept {
            return warnings_;
        }

        void clear() noexcept {
            warnings_.clear();
        }

    private:
        std::vector<AuditWarningRecord> warnings_;
    };

} // namespace net_inventory

#endif //TEST_TELNET_SSH_SOLUTION_CONFIGAUDITOR_H
