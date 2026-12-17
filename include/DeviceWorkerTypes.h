//
// Created by Alexander on 20.11.2026.
//

#ifndef TEST_TELNET_SSH_SOLUTION_DEVICEWORKERTYPES_H
#define TEST_TELNET_SSH_SOLUTION_DEVICEWORKERTYPES_H

#pragma once
#include <boost/asio.hpp>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace net_discovery {

    namespace asio = boost::asio;

// Унифицированная задача для любого протокола (SSH или Telnet)
    struct DeviceTask {
        std::string ip;
        uint16_t port = 22;//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
        std::string username;
        std::string password;

        // Основная команда (или команда снятия FDB в Фазе 2)
        std::string command;

        // Опциональный шаг прогрева FDB (используется в Фазе 2):
        // Если задан — воркер сначала выполняет warmup_command (например, ping свободного IP),
        // затем асинхронно ждёт warmup_delay и только потом выполняет основную command.
        //Команда прогрева (ping)
        std::optional<std::string> warmup_command = std::nullopt;
        //Время ожидания после прогрева до выполнения основной команды
        std::chrono::milliseconds warmup_delay{2500};//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
        std::vector<std::string> error_markers;
        std::string prompt_user;
        std::string prompt_password;
        std::string error_auth;
        std::vector<std::string> prompts;
        std::string pager_off_command;
        std::string pager_prompt;
        std::string exit_command;
        bool fragile_cli = false;
    };

// Унифицированный результат опроса устройства
    struct DeviceResult {
        std::string ip;
        uint16_t port = 0;//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
        bool success = false;
        std::string raw_output;
        std::string error_message;
        bool auth_failed = false;
    };

    // Профиль учётных данных (поддержка отдельных паролей для важных устройств и общих по умолчанию)
    struct CredentialProfile {
        std::string username;
        std::string password;
        std::optional<std::string> target_ip = std::nullopt; // Если задано — приоритет для конкретного IP (UserGate / ядро)
        std::string initial_command = "show running-config"; //TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
        std::string profile_name = "default";//TODO profile_name не используется. Всё должно быть в конфиге
        std::vector<std::string> error_markers;//TODO error_markers не используется
        std::string protocol = "";

    };

// Единый интерфейс пула воркеров для Orchestrator
    class IDeviceWorkerPool {
    public:
        virtual ~IDeviceWorkerPool() = default;

        //Запустить параллельное выполнение команд
        virtual asio::awaitable<std::vector<DeviceResult>> execute_parallel_commands(
                const std::vector<DeviceTask>& tasks,
                std::chrono::milliseconds timeout_ms) = 0;
    };

} // namespace net_discovery

#endif //TEST_TELNET_SSH_SOLUTION_DEVICEWORKERTYPES_H
