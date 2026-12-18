#include "DeviceWorkerTypes.h"
#include "Orchestrator.h"
#include "SshWorkerPool.h"
#include "TcpScanner.h"
#include "TelnetWorkerPool.h"
#include "VendorParser.h"
#include "ConfigLoader.h"
// Подключите ваш заголовочный файл с LocalConfigProvider (из localNetworkConfig.txt)
// #include "LocalConfigProvider.hpp"

#include <boost/asio.hpp>
#include <iostream>
#include <memory>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace asio = boost::asio;
using namespace net_discovery;

// Вспомогательный перевод uint32_t IP (host byte order) в строку для вывода в консоль
std::string u32_to_ip_str(uint32_t ip) {
    return asio::ip::address_v4(ip).to_string();
}

asio::awaitable<void> run_factory_discovery_test(ExternalAppConfig app_cfg, std::string json_path) {
    auto exec = co_await asio::this_coro::executor;

    // 1. Формируем стартовую точку разведки
    // Вариант А: Автоматически из вашего LocalConfigProvider (берём активный адаптер и его подсеть)
    std::vector<SubnetTarget> initial_subnets;



    /*
    // Пример связки с вашим LocalConfigProvider:
    auto local_adapters = LocalConfigProvider::get_active_adapters();
    for (const auto& adapter : local_adapters) {
        if (adapter.has_gateway) {
            uint32_t ip_u32   = asio::ip::make_address_v4(adapter.ip).to_uint();
            uint32_t mask_u32 = asio::ip::make_address_v4(adapter.mask).to_uint();
            uint32_t net_u32  = ip_u32 & mask_u32;
            initial_subnets.push_back(SubnetTarget{ net_u32, mask_u32, "LocalAdapter: " + adapter.name });
        }
    }
    */

    // Вариант Б (для быстрого ручного старта в понедельник): укажите подсеть управления или подсеть шлюза
    if (initial_subnets.empty()) {
        uint32_t start_net  = asio::ip::make_address_v4("10.178.18.0").to_uint(); //10.178.18.0
        uint32_t start_mask = asio::ip::make_address_v4("255.255.254.0").to_uint(); // /23 //255.255.254.0
        initial_subnets.push_back(SubnetTarget{ start_net, start_mask, "Manual Start Subnet" });
    }

    std::cout << "=== СТАРТ РАЗВЕДКИ ТОПОЛОГИИ ЗАВОДА ===\n";
    for (const auto& s : initial_subnets) {
        std::cout << "Стартовая подсеть: " << u32_to_ip_str(s.net_ip)
                  << " / маска " << u32_to_ip_str(s.mask)
                  << " (" << s.source_info << ")\n";
    }

    // 2. Инициализируем все модули движка
    auto scanner = std::make_shared<TcpScanner>(exec, app_cfg.timeouts, app_cfg.limits);
    auto ssh_pool = std::make_shared<SshWorkerPool>(
            exec, app_cfg.timeouts, app_cfg.limits, app_cfg.ssh.kex_methods,
            app_cfg.ssh.hostkey_methods);
    auto telnet_pool = std::make_shared<TelnetWorkerPool>(exec, app_cfg.timeouts, app_cfg.limits);
    auto parser = std::make_shared<net_discovery::UniversalDeviceParser>(
            app_cfg.vendors);

    //std::string json_path = (argc > 1) ? argv[1] : "C:\secret\credentials.json";
    //auto ext_cfg = ConfigLoader::load_from_json(json_path);



    // 3. Создаём Оркестратор и запускаем полный цикл (Фаза 1: BFS -> Фаза 2: FDB)
    //Orchestrator orchestrator(exec, scanner, ssh_pool, telnet_pool, parser, ext_cfg.profiles, ext_cfg.scan_ports);
    Orchestrator orchestrator(exec, scanner, ssh_pool, telnet_pool, parser, app_cfg);

    auto t_start = std::chrono::steady_clock::now();
    co_await orchestrator.run_discovery(initial_subnets);
    auto t_end = std::chrono::steady_clock::now();

    ConfigLoader::save_cache(json_path, orchestrator.get_discovered_devices());
    std::cout << "[Cache] Сохранено привязок устройств: "
              << orchestrator.get_discovered_devices().size() << "\n";

    ConfigLoader::save_fdb_snapshot(
            json_path,
            orchestrator.get_discovered_devices(),
            orchestrator.get_collected_fdb());
    std::cout << "[Snapshot] Сохранено FDB-записей: "
              << orchestrator.get_collected_fdb().size() << "\n";

    auto elapsed_sec = std::chrono::duration_cast<std::chrono::seconds>(t_end - t_start).count();
    std::cout << "\n=== РАЗВЕДКА ЗАВЕРШЕНА ЗА " << elapsed_sec << " СЕК. ===\n";

    co_return;
}

int main(int argc, char* argv[]) {
#ifdef _WIN32
    SetConsoleOutputCP(65001);
    SetConsoleCP(65001);
#endif



    try {
        std::string json_path = (argc > 1) ? argv[1] : "C:\\secret\\credentials.json";
        //auto ext_cfg = ConfigLoader::load_from_json(json_path);
        auto app_cfg = net_discovery::ConfigLoader::load_from_json(json_path);

        asio::io_context io_ctx;
        asio::co_spawn(io_ctx, run_factory_discovery_test(app_cfg, json_path), asio::detached);
        io_ctx.run();
    }
    catch (const std::exception& e) {
        std::cerr << "[FATAL ERROR] " << e.what() << "\n";
        return 1;
    }

    return 0;
}

