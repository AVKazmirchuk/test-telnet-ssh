//
// Created by Alexander on 20.11.2026.
//

#ifndef TEST_TELNET_SSH_SOLUTION_TELNETWORKERPOOL_H
#define TEST_TELNET_SSH_SOLUTION_TELNETWORKERPOOL_H

#pragma once
#include "DeviceWorkerTypes.h"
#include <algorithm>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/experimental/channel.hpp>
#include <cctype>
#include <functional>
#include <memory>
#include <telnetpp/session.hpp>
#include <telnetpp/options/echo/client.hpp>
#include <telnetpp/options/suppress_ga/client.hpp>

namespace net_discovery
{

    using asio::ip::tcp;
    using namespace asio::experimental::awaitable_operators;

    // Адаптер канала (Channel) между Boost.Asio и telnetpp::session для автоматизации без внутреннего цикла чтения
    struct asio_script_channel
    {
        // Ссылка на активный TCP-сокет Boost.Asio, через который отправляются управляющие ответы протокола Telnet
        tcp::socket &socket;
        // Колбэк внутреннего парсера telnetpp: сохраняется при вызове async_read и вызывается вручную из нашей корутины при получении байтов из сокета
        std::function<void(telnetpp::bytes)> telnet_parser_callback = nullptr;

        // Колбэк исходящих данных для telnetpp: отправляет в сокет служебные пакеты согласования опций Telnet (WILL/WONT/DO/DONT)
        void write(telnetpp::bytes data)
        {
            if (!data.empty() && socket.is_open())
            {
                boost::system::error_code ec;

                /*if (socket.remote_endpoint().address().to_string() == "10.178.18.95") {
                    std::cout << "[TX 95] ";
                    for (auto b : data) std::cout << std::hex << (+b) << " ";
                    std::cout << std::dec << "\n";
                }*/
                // Используем синхронную запись, так как telnetpp вызывает ее внутри логики сессии,
                // но сокет находится под управлением асинхронного цикла
                asio::write(socket, asio::buffer(data.data(), data.size()), ec);
            }
        }

        // Регистрация приёмного колбэка от telnetpp::session: вместо запуска фонового чтения сохраняет обработчик,
        // чтобы корутина wait_for_any_prompt сама передавала в него прочитанные из сокета байты
        void async_read(std::function<void(telnetpp::bytes)> callback)
        {
            telnet_parser_callback = std::move(callback);
        }

        // Проверка активности соединения (требуется концептом канала telnetpp): возвращает true, пока TCP-сокет открыт
        bool is_alive() const
        {
            return socket.is_open();
        }

        // Штатное закрытие канала со стороны telnetpp: корректно завершает приём/передачу (shutdown) и закрывает сокет без исключений
        void close()
        {
            if (socket.is_open())
            {
                boost::system::error_code ec;
                //socket.set_option(asio::socket_base::linger(true, 0), ec);
                socket.shutdown(tcp::socket::shutdown_both, ec);
                socket.close(ec);
            }
        }
    };

    //Пул воркеров опроса узлов по Telnet
    class TelnetWorkerPool : public IDeviceWorkerPool
    {
    private:
        asio::any_io_executor executor_;

        // Регистронезависимый поиск любого из ожидаемых промптов в конце/теле буфера
        // Регистронезависимый поиск хотя бы одного ожидаемого приглашения CLI (из списка prompts) в накопленном буфере ответа.
        // Позволяет одновременно ловить варианты разных вендоров ("Username:", "login:", "Password:", "#", ">") независимо от регистра букв
        static bool contains_any_prompt_icase(const std::string &buffer, const std::vector<std::string> &prompts)
        {
            // Копируем буфер и переводим все символы в нижний регистр через unsigned char (безопасно для кириллицы и спецсимволов)
            std::string lower_buf = buffer;
            std::transform(lower_buf.begin(), lower_buf.end(), lower_buf.begin(),
                           [](unsigned char c)
                           { return static_cast<char>(std::tolower(c)); });

            // Перебираем список искомых шаблонов, приводим каждый к нижнему регистру и ищем вхождение в буфере
            for (const auto &p: prompts)
            {
                //Для каждого приглашения, приведя его к нижнему регистру
                std::string lower_p = p;
                std::transform(lower_p.begin(), lower_p.end(), lower_p.begin(),
                               [](unsigned char c)
                               { return static_cast<char>(std::tolower(c)); });
                //Ищем вхождение
                if (lower_buf.find(lower_p) != std::string::npos)
                {
                    return true;
                }
            }
            return false;
        }

        //Проверяет только хвост буфера (последние 16 байт), убеждаясь, что свитч закончил печать и вернул приглашение (# или токен из списка)
        // Проверяет, появился ли в самом конце буфера (хвосте) признак готовности командной строки CLI
        static bool contains_cli_prompt(const std::string &buffer, const std::vector<std::string> &prompts)
        {
            // Вырезаем последние 16 символов буфера — приглашение CLI всегда находится в самом конце вывода
            size_t tail_pos = buffer.size() > 48 ? buffer.size() - 48 : 0;//TODO убрать. Вынести во внешний конфиг
            std::string tail = buffer.substr(tail_pos);
            // Символ '#' в конце строки однозначно означает привилегированный режим командной строки
            if (tail.find('#') != std::string::npos)
            {
                return true;
            }
            // Отсекаем ложные срабатывания на приглашения Eltex ("User Name>" и "User Password>"), которые тоже заканчиваются на '>'
            if (contains_any_prompt_icase(tail, {"name>", "word>"}))//TODO убрать. Вынести во внешний конфиг
            {
                return false;
            }
            // Проверяем остальные переданные маркеры окончания вывода только в пределах хвоста
            return contains_any_prompt_icase(tail, prompts);
        }

        // Очистка и пролистывание постраничного вывода (--More--)
        // Обработчик постраничного вывода (пейджера): если коммутатор приостановил вывод маркером "--More--",
        // вырезает этот маркер из буфера (чтобы не портить парсинг таблиц) и отправляет пробел (" ") для загрузки следующей страницы
        static bool handle_pager_if_present(std::string &buffer, telnetpp::session &session)
        {
            // Ищем типичные маркеры пейджера Cisco/Huawei/Eltex/D-Link
            // Типичные маркеры постраничного вывода для разных вендоров
            const std::vector<std::string> pagers = {"--More--", "-- More --", "---- More ----", "Next Page"};//TODO убрать. Вынести во внешний конфиг

            //Для каждого маркера
            for (const auto &pager: pagers)
            {
                //Искать в буфере этот маркер
                size_t pos = buffer.find(pager);
                // Если встретили приглашение следующей страницы
                if (pos != std::string::npos)
                {
                    // Вырезаем сам маркер пейджера, чтобы он не портил парсинг таблиц
                    buffer.erase(pos, pager.size());
                    // Отправляем пробел для получения следующей страницы
                    send_text(session, " ");
                    return true;
                }
            }
            return false;
        }

        /**
         * @brief Неблокирующее ожидание любого промпта из списка с автопролистыванием --More--
         */
        // Асинхронный цикл чтения вывода из Telnet-сессии до появления любого ожидаемого приглашения из target_prompts.
        // Фильтрует управляющие байты Telnet через telnetpp, автоматически пролистывает "--More--" и защищён общим таймаутом
        asio::awaitable<bool> wait_for_any_prompt(
                tcp::socket &socket,
                asio_script_channel &channel,
                telnetpp::session &session,
                std::string &session_buffer,
                const std::vector<std::string> &target_prompts,
                std::chrono::milliseconds timeout_ms,
                bool is_cli_step = false) //признак ожидания вывода после команды или ввода пароля
        {
            // Временный байтовый буфер для чтения очередной порции «сырых» данных из TCP-сокета (4 КБ за один вызов)
            std::vector<char> recv_buffer(4096);

            // Асинхронный таймер для ограничения времени ожидания следующего пакета от коммутатора
            asio::steady_timer timer(socket.get_executor());

            // По умолчанию задаём полный таймаут, переданный снаружи (например, 5 сек для авторизации или 15 сек для команды)
            std::chrono::milliseconds step_wait = timeout_ms;
            // Адаптивная оптимизация для режима CLI: если мы уже получили более 30 байт ответа,
            // сокращаем таймаут тишины до 1.5 сек (чтобы не ждать все 15 сек, если у свитча нестандартное приглашение вместо '#')
            if (is_cli_step && session_buffer.size() > 30)//TODO убрать. Вынести во внешний конфиг
            {
                step_wait = std::chrono::milliseconds(1500);//TODO убрать. Вынести во внешний конфиг
            }
            // Запускаем отсчёт таймера на вычисленное время
            timer.expires_after(step_wait);


            // Читаем данные из сокета в цикле, пока в буфере не появится ожидаемое приглашение:
            // в режиме CLI (is_cli_step == true) проверяем только хвост буфера, на этапе авторизации — весь буфер целиком
            while (!(is_cli_step ? contains_cli_prompt(session_buffer, target_prompts)
                                 : contains_any_prompt_icase(session_buffer, target_prompts)))
            {

                // Код ошибки чтения из сокета (чтобы не выбрасывать исключение при обрыве соединения)
                boost::system::error_code ec;
                // Асинхронная гонка (||): ждём, что наступит раньше — приход новых байтов в сокет (индекс 0) или срабатывание таймера (индекс 1)
                auto race_result = co_await (
                        socket.async_read_some(asio::buffer(recv_buffer),
                                               asio::redirect_error(asio::use_awaitable, ec)) ||
                        timer.async_wait(asio::use_awaitable)
                );

                // Если сработал таймер или обрыв: в режиме CLI при наличии ответа (> 30 байт) считаем, что свитч
                // просто не вывел символ '#' после таблицы (особенность некоторых прошивок, например TFortis) —
                // посылаем "\r\n" для обновления строки и засчитываем успешное чтение
                if (race_result.index() == 1 || ec)
                {
                    if (is_cli_step && session_buffer.size() > 30)//TODO убрать. Вынести во внешний конфиг
                    {
                        send_text(session, "\r\n");
                        //Буфер прочитан
                        co_return true;
                    }
                    co_return false; // Таймаут или обрыв сокета
                }

                // Извлекаем из результата гонки количество байт, прочитанных из сокета (индекс 0 в variant)
                size_t bytes_received = std::get<0>(race_result);
                //Если что-то прочитано и парсер определён
                if (bytes_received > 0 && channel.telnet_parser_callback)
                {

                    //if (socket.remote_endpoint().address().to_string() == "10.178.18.95") {
                    //std::cout << "[RX 95] ";
                    //for (size_t i = 0; i < bytes_received; ++i) std::cout << std::hex << (+static_cast<unsigned char>(recv_buffer[i])) << " ";
                    //std::cout << std::dec << "\n";
                    //}

                    // Оборачиваем сырые байты в невладеющее представление telnetpp::bytes (указатель + размер)
                    telnetpp::bytes view{reinterpret_cast<uint8_t *>(recv_buffer.data()), bytes_received};
                    // Передаём байты в парсер telnetpp: он отфильтрует служебные коды Telnet и синхронно допишет чистый текст в session_buffer
                    channel.telnet_parser_callback(view);

                    // Если свитч остановился на --More--, листаем дальше и продлеваем таймер
                    // Если свитч остановился на --More--, листаем дальше и заново запускаем таймер ожидания новой страницы (с учётом адаптивного порога 1.5 сек для CLI)
                    handle_pager_if_present(session_buffer, session);

                    // Обновляем таймер тишины при каждом полученном пакете данных (а не только при --More--),
                    // чтобы длинный многопакетный вывод не оборвался по истечении 1.5 сек от первого пакета
                    // По умолчанию задаём полный таймаут, переданный снаружи (например, 5 сек для авторизации или 15 сек для команды)
                    step_wait = timeout_ms;
                    // Адаптивная оптимизация для режима CLI: если мы уже получили более 30 байт ответа,
                    // сокращаем таймаут тишины до 1.5 сек (чтобы не ждать все 15 сек, если у свитча нестандартное приглашение вместо '#')
                    if (is_cli_step && session_buffer.size() > 30)//TODO убрать. Вынести во внешний конфиг
                    {
                        step_wait = std::chrono::milliseconds(1500);//TODO убрать. Вынести во внешний конфиг
                    }
                    // Запускаем отсчёт таймера на вычисленное время
                    timer.expires_after(step_wait);
                }

            }
            co_return true;
        }
            /**
             * @brief Скриптовый CLI-диалог с поддержкой прогрева FDB и нестандартных портов
             */
            // Полный сценарий работы с одним коммутатором в рамках одной Telnet-сессии:
            // TCP-подключение -> авторизация (Login/Password) -> [опционально: ping прогрева + пауза] -> выполнение целевой CLI-команды и сбор вывода
            asio::awaitable<DeviceResult> execute_single_telnet(DeviceTask task, std::chrono::milliseconds timeout_ms)
            {
                //Унифицированный результат опроса устройства
                DeviceResult result;
                //Назначить адрес
                result.ip = task.ip;
                //Назначить порт
                result.port = task.port;

                //Инициализировать сокет
                tcp::socket socket(executor_);


                // RAII-обёртка: гарантирует принудительное закрытие TCP-сокета при любом выходе из корутины (успех, ошибка или исключение)
                struct SocketCloser
                {
                    tcp::socket &s;

                    ~SocketCloser()
                    {
                        if (s.is_open())
                        {
                            boost::system::error_code ec;
                            // Принудительный сброс соединения (TCP RST, таймаут 0), чтобы сразу освободить сокет ОС без зависания в TIME_WAIT
                            //s.set_option(asio::socket_base::linger(true, 0), ec);
                            s.shutdown(tcp::socket::shutdown_both, ec);
                            s.close(ec);
                        }
                    }
                } socket_guard{socket};


                //Создать адаптер канала
                asio_script_channel script_channel{socket};
                //Создать сессию адаптера канала
                telnetpp::session session(script_channel);

                //Буфер сессии
                std::string session_buffer;

                // Регистрируем колбэк приёма: сюда telnetpp будет передавать уже очищенный от управляющих Telnet-байтов текст, а мы дописываем его в общий буфер сессии
                session.async_read([&](telnetpp::bytes data)
                                   {
                                       if (!data.empty())
                                       {
                                           session_buffer.append(reinterpret_cast<char const *>(data.data()),
                                                                 data.size());
                                       }
                                   });


                try
                {
                    // Резолвер DNS/IP: преобразует строковые IP-адрес и порт в бинарные сетевые конечные точки (endpoints) для подключения сокета
                    tcp::resolver resolver(executor_);

                    // Асинхронно разрешаем адрес и порт в список конечных точек (endpoints), не блокируя поток io_context для других воркеров
                    auto endpoints = co_await resolver.async_resolve(task.ip, std::to_string(task.port),
                                                                     asio::use_awaitable);

                    // Создаём таймер для ограничения времени TCP-подключения
                    asio::steady_timer connect_timer(executor_);
                    // Запускаем отсчёт таймаута на величину timeout_ms
                    connect_timer.expires_after(timeout_ms);
                    // Асинхронная гонка (||): ждём, что завершится раньше — подключение (индекс 0) или таймер (индекс 1)
                    auto conn_race = co_await (
                            // Асинхронная гонка (||): ждём, что завершится раньше — TCP-рукопожатие по списку endpoints (0) или таймаут таймера (1)
                            asio::async_connect(socket, endpoints, asio::use_awaitable) ||
                            connect_timer.async_wait(asio::use_awaitable)
                    );
                    // Если первым сработал таймер (index == 1) — фиксируем ошибку таймаута и выходим (socket_guard сам закроет сокет)
                    if (conn_race.index() == 1)
                    {
                        result.error_message = "Telnet connect timed out";
                        //Выходим из функции
                        co_return result;
                    }

                    // Активируем Echo ПОСЛЕ того, как TCP-сокет открыт, чтобы IAC DO ECHO реально ушёл в сеть!
                    //Этот блок настраивает согласование стандартных опций протокола Telnet (RFC 857 и RFC 858), без которых многие коммутаторы отказываются переходить к диалогу логина/пароля.
                    // Создаём клиентский обработчик опции ECHO (позволяет удалённому коммутатору самому эхо-дублировать вводимые символы)
                    telnetpp::options::echo::client echo_client{session};
                    // Регистрируем обработчик опции ECHO в менеджере Telnet-сессии
                    session.install(echo_client);
                    // Активируем опцию: отправляем коммутатору управляющий пакет IAC DO ECHO
                    echo_client.activate();

                    // Создаём клиентский обработчик опции Suppress Go Ahead (SGA — отключает полудуплексный режим поочерёдной передачи)
                    telnetpp::options::suppress_ga::client sga_client(session);
                    // Регистрируем обработчик опции SGA в менеджере Telnet-сессии
                    session.install(sga_client);
                    // Активируем опцию: отправляем пакет IAC DO SUPPRESS-GO-AHEAD для нормального полнодуплексного обмена по TCP
                    sga_client.activate();

                    // Неблокирующая пауза 350 мс: даём коммутатору время обработать согласование Telnet-опций (ECHO/SGA)
                    // и прислать приветственный баннер с приглашением Login до отправки лишнего "\r\n"
                    asio::steady_timer init_delay(executor_);
                    init_delay.expires_after(std::chrono::milliseconds(350));//TODO убрать. Вынести во внешний конфиг
                    boost::system::error_code delay_ec;
                    co_await init_delay.async_wait(asio::redirect_error(asio::use_awaitable, delay_ec));


                    //// Максимальный таймаут ожидания ответа коммутатора на каждом шаге диалога авторизации (Login -> Password -> CLI)
                    std::chrono::milliseconds auth_step_timeout = std::chrono::milliseconds(5000);//TODO убрать. Вынести во внешний конфиг

                    const std::vector<std::string> login_prompts = task.prompt_user.empty()
                                                                   ? std::vector<std::string>{"user name>", "username:", "login:", "user:"}//TODO убрать. Вынести во внешний конфиг
                                                                   : std::vector<std::string>{task.prompt_user};
                    const std::vector<std::string> pass_prompts = task.prompt_password.empty()
                                                                  ? std::vector<std::string>{"user password>", "password:", "pass:"}//TODO убрать. Вынести во внешний конфиг
                                                                  : std::vector<std::string>{task.prompt_password};
                    const std::vector<std::string> cli_prompts = task.prompts.empty()
                                                                 ? std::vector<std::string>{"#", ">"}//TODO убрать. Вынести во внешний конфиг
                                                                 : task.prompts;


                    // 1. Ждём приглашения логина

                    bool already_logged_in = false;
                    std::vector<std::string> init_prompts = login_prompts;
                    init_prompts.insert(init_prompts.end(), cli_prompts.begin(), cli_prompts.end());

                    //if (!contains_any_prompt_icase(session_buffer, init_prompts)) send_text(session, "\r\n");

                    if (session_buffer.empty()) send_text(session, "\r\n");

                    if (!co_await wait_for_any_prompt(socket, script_channel, session, session_buffer, init_prompts, auth_step_timeout)) {
                        send_text(session, "\r\n");
                        if (!co_await wait_for_any_prompt(socket, script_channel, session, session_buffer, init_prompts, auth_step_timeout)) {
                            result.error_message = "Timeout waiting for Login prompt";
                            co_return result;
                        }
                    }

                    if (!contains_any_prompt_icase(session_buffer, login_prompts) && contains_cli_prompt(session_buffer, cli_prompts)) {
                        already_logged_in = true;
                    }

                    // Если коммутатор после паузы ничего не прислал сам — отправляем "\r\n", чтобы вызвать приглашение входа
                    //if (session_buffer.empty())
                    //{
                    //    //Будем его
                    //    send_text(session, "\r\n");
                    //}

                    // Ждём приглашение логина; если за 5 сек ответа нет (первый Enter мог потеряться при инициализации), пробуем разбудить свитч повторно
                    //if (!co_await wait_for_any_prompt(socket, script_channel, session, session_buffer, login_prompts,
                    //                                  auth_step_timeout))
                    //

                        //Ещё раз будем его
                    //    send_text(session, "\r\n");

                        //Если и во второй раз он не прислал ничего
                    //    if (!co_await wait_for_any_prompt(socket, script_channel, session, session_buffer,
                    //                                      login_prompts, auth_step_timeout))
                    //    {
                    //        result.error_message = "Timeout waiting for Login prompt";
                            //Выходим из функции
                    //        co_return result;
                    //    }
                    //}

                    // Если в приветственном баннере опознан TFortis, но текущая задача запущена с профилем другого вендора (не содержит команд switch/mac/fdb) —
                    // досрочно прерываем сессию до ввода пароля, чтобы не тратить время и не занимать единственный Telnet-слот свитча
                    // ВРЕМЕННЫЙ ФИЛЬТР (TODO: вынести идентификацию вендора в конфиг):
                    // досрочно прерываем сессию, если по баннеру виден TFortis, а задача запущена с командой другого профиля,
                    // чтобы не блокировать единственный Telnet-слот свитча перебором чужих паролей


                    // Небольшая пауза (250 мс) перед вводом логина: страховка, чтобы медленный контроллер свитча гарантированно дослал хвост баннера и открыл буфер ввода
                    asio::steady_timer step_delay1(executor_);
                    step_delay1.expires_after(std::chrono::milliseconds(400));//TODO убрать. Вынести во внешний конфиг
                    boost::system::error_code delay_ec1;
                    co_await step_delay1.async_wait(asio::redirect_error(asio::use_awaitable, delay_ec1));

                    //if (task.ip == "10.178.18.184") {
                    //std::cout << "[DEBUG 184 CRED] user_len=" << task.username.size()
                    //          << " pass_len=" << task.password.size() << " pass_hex=";
                    //    for (unsigned char c : task.password) std::cout << std::hex << (+c) << " ";
                    //    std::cout << std::dec << "\n";
                    //}

                    //if (task.ip == "10.178.18.184") {
                    //std::cout << "[DEBUG 184] buf_before_input_user = [" << session_buffer << "]\n";
                    //}
                    //if (task.ip == "10.178.18.194") std::cout << "[DEBUG 194] buf=[" << session_buffer << "]\n";

                    if (!already_logged_in)
                    {
                        //Очистить буфер, чтобы не мешало ждать следующий ответ (приглашение пароля)
                        session_buffer.clear();

                        // Корутина «человеческого» ввода текста: отправляет строку посимвольно с паузой 20 мс,
                        // чтобы слабые контроллеры коммутаторов (особенно TFortis) не теряли символы при переполнении буфера UART/Telnet
                        co_await send_text_paced(executor_, session, task.username, true);

                        //if (task.ip == "10.178.18.184") {
                        //std::cout << "[DEBUG 184] buf_after_input_user = [" << session_buffer << "]\n";
                        //}
                        //if (task.ip == "10.178.18.194") std::cout << "[DEBUG 194] buf=[" << session_buffer << "]\n";

                        /*{
                            std::string p = task.username + std::string("\r\n", 2);
                            boost::system::error_code wec;
                            asio::write(socket, asio::buffer(p), wec);
                        }*/

                        // 2. Ждём приглашения пароля
                        // Ждём приглашения ввода пароля (из списка pass_prompts) в течение auth_step_timeout
                        if (!co_await wait_for_any_prompt(socket, script_channel, session, session_buffer, pass_prompts,
                                                          auth_step_timeout))
                        {
                            // Берём последние 60 символов буфера ("хвост" ответа свитча) для диагностики причины сбоя в логе
                            std::string tail =
                                    session_buffer.size() > 60 ? session_buffer.substr(session_buffer.size() - 60)//TODO убрать. Вынести во внешний конфиг
                                                               : session_buffer;
                            // Заменяем переводы строк (\r, \n) на пробелы, чтобы сообщение об ошибке в консоли не разрывалось на несколько строк
                            for (char &c: tail)
                            {
                                if (c == '\r' || c == '\n') c = ' ';
                            }
                            result.error_message = "Timeout waiting for Password prompt. Tail: [" + tail + "]";
                            co_return result;
                        }

                        // Небольшая пауза (150 мс) после приглашения пароля: даём коммутатору время переключить консоль в режим ввода пароля
                        asio::steady_timer step_delay2(executor_);
                        step_delay2.expires_after(std::chrono::milliseconds(350));//TODO убрать. Вынести во внешний конфиг
                        boost::system::error_code delay_ec2;
                        co_await step_delay2.async_wait(asio::redirect_error(asio::use_awaitable, delay_ec2));

                        //if (task.ip == "10.178.18.184") {
                        //std::cout << "[DEBUG 184] buf_before_input_password = [" << session_buffer << "]\n";
                        //}
                        //if (task.ip == "10.178.18.194") std::cout << "[DEBUG 194] buf=[" << session_buffer << "]\n";

                        //Очистить буфер, чтобы не мешало ждать следующий ответ (приглашение пароля)
                        session_buffer.clear();

                        // Корутина «человеческого» ввода текста: отправляет строку посимвольно с паузой 20 мс,
                        // чтобы слабые контроллеры коммутаторов (особенно TFortis) не теряли символы при переполнении буфера UART/Telnet
                        co_await send_text_paced(executor_, session, task.password, true);

                        //if (task.ip == "10.178.18.184") {
                        //std::cout << "[DEBUG 184] buf_after_input_password = [" << session_buffer << "]\n";
                        //}
                        //if (task.ip == "10.178.18.194") std::cout << "[DEBUG 194] buf=[" << session_buffer << "]\n";

                        /*{
                            std::string p = task.password + "\r";
                            boost::system::error_code wec;
                            asio::write(socket, asio::buffer(p), wec);
                        }*/

                        /*{
                            std::string full_pass = task.password + std::string("\r\n", 2);
                            asio::steady_timer byte_timer(executor_);
                            boost::system::error_code wec;
                            for (char ch : full_pass) {
                                asio::write(socket, asio::buffer(&ch, 1), wec);
                                byte_timer.expires_after(std::chrono::milliseconds(15));
                                co_await byte_timer.async_wait(asio::redirect_error(asio::use_awaitable, wec));
                            }
                        }*/

                        // Маркеры завершения проверки пароля: либо успешный вход в CLI ("#"), либо явный отказ/повторный запрос логина
                        std::vector<std::string> auth_or_cli_prompts = cli_prompts;
                        if (!task.error_auth.empty()) auth_or_cli_prompts.push_back(task.error_auth);
                        auth_or_cli_prompts.insert(auth_or_cli_prompts.end(),
                                                   {"incorrect", "failed", "invalid", "bad password"});//TODO убрать. Вынести во внешний конфиг
                        // Читаем ответ свитча до появления любого из маркеров (чтобы не ждать весь таймаут при неверном пароле);
                        // возвращаемый bool не проверяем, так как содержимое буфера разберём ниже
                        co_await wait_for_any_prompt(socket, script_channel, session, session_buffer,
                                                     auth_or_cli_prompts,
                                                     auth_step_timeout, true);



                        //if (task.ip == "10.178.18.194") std::cout << "[DEBUG 194 AFTER_PASS] buf=[" << session_buffer << "]\n";

                        // Ждём оперативного приглашения CLI ("#" или ">")
                        /*if (!co_await wait_for_any_prompt(socket, script_channel, session, session_buffer, cli_prompts, auth_step_timeout, true)) {
                            if (contains_any_prompt_icase(session_buffer, login_prompts)) {
                                session_buffer.clear();
                                send_text(session, task.username + "\r\n");
                                if (co_await wait_for_any_prompt(socket, script_channel, session, session_buffer, pass_prompts, auth_step_timeout)) {
                                    session_buffer.clear();
                                    send_text(session, task.password + "\r\n");
                                    if (!co_await wait_for_any_prompt(socket, script_channel, session, session_buffer, cli_prompts, auth_step_timeout, true)) {
                                        result.error_message = "Auth/CLI failed on retry. Tail: [" + session_buffer + "]";
                                        co_return result;
                                    }
                                } else {
                                    result.error_message = "Timeout waiting for Password prompt on retry";
                                    co_return result;
                                }
                            } else {
                                result.error_message = "Auth/CLI failed. Tail: [" + session_buffer + "]";
                                co_return result;
                            }
                        }*/

                        //if (task.ip == "10.178.18.184") {
                        //std::cout << "[DEBUG 184] after_1st_pass = [" << session_buffer << "]\n";
                        //}

                        // 3. Если пароль не прошёл - пробуем ещё раз ввести логин и пароль.
                        // Результат ввода пароля (есть ли символ #, пароль подошёл)
                        // Проверяем, появился ли в самом конце буфера (хвосте) знак '#' — признак успешного входа в консоль
                        bool auth_rejected = (!task.error_auth.empty() &&
                                              contains_any_prompt_icase(session_buffer, {task.error_auth})) ||
                                             contains_any_prompt_icase(session_buffer, {
                                                     "incorrect", "failed", "invalid", "bad password", "login:",//TODO убрать. Вынести во внешний конфиг
                                                     "password:", "user name>"//TODO убрать. Вынести во внешний конфиг
                                             });

                        bool auth_ok = contains_cli_prompt(session_buffer, cli_prompts) ||
                                       (!auth_rejected && session_buffer.size() > task.password.size() + 2);

                        // Если с первого раза войти не удалось, но свитч снова ждёт логин — делаем повторную попытку входа
                        if (!auth_ok)
                        {
                            // Если знак '#' не получен — проверяем, не предложил ли свитч ввести логин повторно
                            if (contains_any_prompt_icase(session_buffer, login_prompts))
                            {
                                //Очистить буфер, чтобы не мешало ждать следующий ответ (приглашение пароля)
                                session_buffer.clear();
                                //send_text(session, task.username + "\r\n");
                                // Корутина «человеческого» ввода текста: отправляет строку посимвольно с паузой 20 мс,
                                // чтобы слабые контроллеры коммутаторов (особенно TFortis) не теряли символы при переполнении буфера UART/Telnet
                                // Повторно отправляем логин (task.username) посимвольно
                                co_await send_text_paced(executor_, session, task.username, true);

                                // Выдерживаем паузу 200 мс, чтобы коммутатор успел обработать логин и выдать приглашение пароля
                                asio::steady_timer step_delay3(executor_);
                                step_delay3.expires_after(std::chrono::milliseconds(200));//TODO убрать. Вынести во внешний конфиг
                                boost::system::error_code delay_ec3;
                                co_await step_delay3.async_wait(asio::redirect_error(asio::use_awaitable, delay_ec3));

                                // Ждём появления приглашения пароля (pass_prompts) в течение auth_step_timeout
                                if (co_await wait_for_any_prompt(socket, script_channel, session, session_buffer,
                                                                 pass_prompts, auth_step_timeout))
                                {
                                    // Очищаем буфер от текста приглашения пароля
                                    session_buffer.clear();
                                    //send_text(session, task.password + "\r\n");

                                    // Пауза 150 мс: даём коммутатору переключить буфер в режим приёма пароля
                                    asio::steady_timer step_delay4(executor_);
                                    step_delay4.expires_after(std::chrono::milliseconds(150));//TODO убрать. Вынести во внешний конфиг
                                    boost::system::error_code delay_ec4;
                                    co_await step_delay4.async_wait(
                                            asio::redirect_error(asio::use_awaitable, delay_ec4));

                                    // Повторно отправляем пароль посимвольно
                                    co_await send_text_paced(executor_, session, task.password, true);

                                    // Читаем ответ свитча до появления любого из маркеров (чтобы не ждать весь таймаут при неверном пароле);
                                    // возвращаемый bool не проверяем, так как содержимое буфера разберём ниже
                                    co_await wait_for_any_prompt(socket, script_channel, session, session_buffer,
                                                                 auth_or_cli_prompts, auth_step_timeout, true);
                                    //if (task.ip == "10.178.18.194") std::cout << "[DEBUG 194 AFTER_PASS] buf=[" << session_buffer << "]\n";
                                    // Проверяем, появился ли в самом конце буфера (хвосте) знак '#' — признак успешного входа в консоль
                                    auth_ok = contains_cli_prompt(session_buffer, cli_prompts);
                                }
                            }
                        }

                        // Если второй раз войти не удалось
                        if (!auth_ok)
                        {
                            result.error_message = "Auth/CLI failed. Tail: [" + session_buffer + "]";
                            //завершаем работу с устройством
                            co_return result;
                        }

                        // Очищаем буфер от текста
                        session_buffer.clear();

                    }

                    // 4. Если задана команда прогрева FDB (Фаза 2: ping + пауза в той же сессии)
                    // Проверяем, что команда прогрева задана (не nullopt) и сама строка команды не пустая ("")
                    if (task.warmup_command.has_value() && !task.warmup_command->empty())
                    {
                        if (!task.pager_off_command.empty()) {
                            session_buffer.clear();
                            co_await send_text_paced(executor_, session, task.pager_off_command, true);
                            co_await wait_for_any_prompt(socket, script_channel, session, session_buffer, cli_prompts, auth_step_timeout, true);
                        }

                        //std::string ping_payload = *task.warmup_command + "\r\n";
                        //send_text(session, *task.warmup_command + "\r\n");
                        // Посимвольно отправляем команду прогрева (например, ping на свободный IP-маяк)
                        co_await send_text_paced(executor_, session, *task.warmup_command, true);
                        // Ждём завершения выполнения ping и возврата приглашения CLI ('#')
                        co_await wait_for_any_prompt(socket, script_channel, session, session_buffer, cli_prompts,
                                                     timeout_ms);
                        // Очищаем вывод команды ping из буфера, чтобы он не попал в итоговую MAC-таблицу
                        session_buffer.clear();

                        // Выдерживаем паузу синхронизации (по умолчанию 2500 мс из Orchestrator/DeviceTask),
                        // чтобы транзитные коммутаторы успели обновить свои таблицы FDB после прохождения ARP/ICMP-пакетов
                        asio::steady_timer warmup_timer(executor_);
                        warmup_timer.expires_after(task.warmup_delay);
                        boost::system::error_code ec;
                        co_await warmup_timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                    }

                    // 5. Отправляем целевую команду и ждём возврата любого CLI-промпта ("#" или ">")
                    //std::string cmd_payload = task.command + "\r\n";
                    // Разбиваем task.command по ';' и выполняем по очереди

                    //Общий вывод результатов команд
                    std::string full_output;
                    //Текущая позиция в строке
                    size_t start = 0;
                    // Разбираем строку команд по разделителю ';' и последовательно выполняем каждую на коммутаторе
                    //Пока текущая позиция не вышла за строку
                    while (start <= task.command.size())
                    {
                        //Определить следующую позицию символа ";"
                        size_t sep = task.command.find(';', start);
                        //Если символа нет - тогда взять подстроку с текущей позиции. Если символ есть - взять подстроку с текущей позиции и до символа
                        std::string single_cmd = (sep == std::string::npos)
                                                 ? task.command.substr(start)
                                                 : task.command.substr(start, sep - start);

                        // Обрезаем пробелы и управляющие символы по краям команды (trim); пустые части пропускаем
                        size_t first = single_cmd.find_first_not_of(" \t\r\n");
                        if (first != std::string::npos)
                        {
                            size_t last = single_cmd.find_last_not_of(" \t\r\n");
                            single_cmd = single_cmd.substr(first, last - first + 1);

                            // Очищаем вывод команды из буфера, чтобы он не попал в итоговую MAC-таблицу
                            session_buffer.clear();
                            //send_text(session, single_cmd + "\r\n");


                            if (!task.pager_off_command.empty()) {
                                session_buffer.clear();
                                co_await send_text_paced(executor_, session, task.pager_off_command, true);
                                co_await wait_for_any_prompt(socket, script_channel, session, session_buffer, cli_prompts, auth_step_timeout, true);
                            }

                            //Посимвольно вводим команду
                            co_await send_text_paced(executor_, session, single_cmd, true);

                            //Ждём её завершения (до 15 сек для длинных конфигов)
                            if (!co_await wait_for_any_prompt(socket, script_channel, session, session_buffer,
                                                              cli_prompts, std::chrono::milliseconds(15000), true))//TODO убрать. Вынести во внешний конфиг
                            {
                                //result.error_message = "Timeout waiting for output of: " + single_cmd;
                                //Если в выводе произошла ошибка - записываем в результат
                                result.error_message = "Timeout on [" + single_cmd + "], buf=[" + session_buffer + "]";
                                //Выйти из функции
                                co_return result;
                            }

                            // Проверяем ответ коммутатора на наличие маркеров синтаксической ошибки CLI
                            // Даже если свитч штатно вернул '#', проверяем буфер на сообщения об отказе CLI
                            // (например, "% Invalid input" или "Unknown command" при отправке команды от другого вендора)
                            for (const auto &marker: task.error_markers)
                            {
                                if (!marker.empty() && session_buffer.find(marker) != std::string::npos)
                                {
                                    result.error_message = "CLI rejected [" + single_cmd + "] with: " + marker;
                                    co_return result;
                                }
                            }

                            // Сохраняем полученный вывод текущей команды в общий накопитель
                            full_output += session_buffer;
                            full_output += "\n";
                        }

                        // Если разделитель ';' больше не встречался — это была последняя команда, выходим из цикла; иначе сдвигаемся за ';'
                        if (sep == std::string::npos) break;
                        //иначе сдвигаемся за ';'
                        start = sep + 1;
                    }

                    // Штатно завершаем CLI-сессию на коммутаторе, чтобы он сам освободил Telnet-слот (критично для свитчей с лимитом сессий)
                    send_text(session, "exit\r\n");//TODO убрать. Вынести во внешний конфиг

                    // Короткая пауза 150 мс, чтобы пакет с командой exit успел уйти в сеть до закрытия сокета в socket_guard
                    //asio::steady_timer step_delay5(executor_);
                    //step_delay5.expires_after(std::chrono::milliseconds(150));
                    //boost::system::error_code delay_ec5;
                    //co_await step_delay5.async_wait(asio::redirect_error(asio::use_awaitable, delay_ec5));

                    //Ожидание EOF
                    asio::steady_timer exit_timer(executor_);
                    exit_timer.expires_after(std::chrono::milliseconds(3500));//TODO убрать. Вынести во внешний конфиг
                    auto wait_eof = [&]() -> asio::awaitable<void> {
                        char drain[256];//TODO убрать. Вынести во внешний конфиг
                        boost::system::error_code read_ec;
                        for (;;) {
                            co_await socket.async_read_some(
                                    asio::buffer(drain), asio::redirect_error(asio::use_awaitable, read_ec));
                            if (read_ec) break; // Свитч сам закрыл сессию (FIN/EOF)
                        }
                    };
                    co_await (wait_eof() || exit_timer.async_wait(asio::use_awaitable));

                    //Возвращаем успешный результат
                    result.success = true;
                    result.raw_output = std::move(full_output);
                    co_return result;

                }
                catch (const std::exception &e)
                {
                    result.error_message = std::string("Telnet exception: ") + e.what();
                }

                co_return result;
            }

            // Вспомогательная отправка строки в сессию telnetpp (совместимо со std::span / gsl::span)
            // Отправляет строку в Telnet-сессию без копирования (приводит указатель char* к unsigned char* для telnetpp::bytes)
            static void send_text(telnetpp::session &session, std::string_view text)
            {
                const auto *ptr = reinterpret_cast<const unsigned char *>(text.data());
                session.write(telnetpp::bytes(ptr, text.size()));
            }

            // Корутина «человеческого» ввода текста: отправляет строку посимвольно с паузой 20 мс,
            // чтобы слабые контроллеры коммутаторов (особенно TFortis) не теряли символы при переполнении буфера UART/Telnet
            asio::awaitable<void>
            send_text_paced(asio::any_io_executor exec, telnetpp::session &session, std::string_view text,
                            bool send_crlf = true)
            {
                asio::steady_timer pace(exec);
                boost::system::error_code ec;
                // Перебираем строку по одному символу
                for (char c: text)
                {
                    // Отправляем текущий символ в Telnet-сессию
                    send_text(session, std::string_view(&c, 1));
                    // Выдерживаем паузу 20 мс между нажатиями клавиш
                    pace.expires_after(std::chrono::milliseconds(20));//TODO убрать. Вынести во внешний конфиг
                    co_await pace.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                }
                // Если требуется — завершаем ввод переводом строки (аналог нажатия Enter)
                if (send_crlf) {
                    send_text(session, "\r\n");
                }

            }



            public:
            explicit TelnetWorkerPool(asio::any_io_executor
            exec) : executor_(exec)
            {}

            // Диспетчер параллельного Telnet-опроса: помещает все задачи в закрытый канал Asio, запускает пул из
            // max_concurrent_workers корутин-воркеров для одновременного опроса коммутаторов и ждёт завершения всей группы
            asio::awaitable<std::vector<DeviceResult>> execute_parallel_commands(
                    const std::vector<DeviceTask> &tasks,
                    std::chrono::milliseconds timeout_ms,
            size_t max_concurrent_workers) override
            {
                //Контейнер унифицированных результатов опроса устройств
                std::vector<DeviceResult> total_results;

                //Если задачи отсутствуют - завершить функцию
                if (tasks.empty())
                {
                    co_return total_results;
                }

                //Зарезервировать размер контейнера
                total_results.reserve(tasks.size());
                //Вычислить количество воркеров
                //size_t effective_workers = std::min(max_concurrent_workers, tasks.size());
                size_t effective_workers = 4;//TODO убрать. Вынести во внешний конфиг

                // Потокобезопасная асинхронная очередь (канал Asio) с буфером на tasks.size() элементов для распределения задач между корутинами-воркерами
                asio::experimental::channel<void(boost::system::error_code, DeviceTask)> task_channel(executor_,
                                                                                                      tasks.size());

                //Для каждой задачи
                for (const auto &task: tasks)
                {
                    // Мгновенно (неблокирующе) помещаем задачу в буфер канала; место гарантировано, так как ёмкость канала равна tasks.size()
                    task_channel.try_send(boost::system::error_code{}, task);
                }

                // Сигнализируем воркерам, что новых задач больше не поступит; после вычитки всех задач из буфера async_receive вернёт channel_closed
                task_channel.close();

                // Корутинная лямбда, описывающая цикл работы одного воркера: извлекает задачу из канала, опрашивает устройство по Telnet и сохраняет результат
                auto worker = [&](std::vector<DeviceResult> &shared_results) -> asio::awaitable<void>
                {
                    try
                    {
                        for (;;)
                        {
                            boost::system::error_code ec;
                            // Асинхронно извлекаем следующую задачу из канала; если канал опустел и закрыт, ошибка запишется в ec без выброса исключения
                            DeviceTask task = co_await task_channel.async_receive(
                                    asio::redirect_error(asio::use_awaitable, ec));

                            // Штатный выход из цикла: все задачи из буфера разобраны, а сам канал закрыт
                            if (ec == asio::experimental::channel_errc::channel_closed)
                            {
                                break;
                            }

                            // Запускаем корутину опроса одного устройства по Telnet (перемещаем задачу без копирования) и ждём её завершения
                            DeviceResult res = co_await execute_single_telnet(std::move(task), timeout_ms);
                            //Добавить результат в контейнер результатов
                            shared_results.push_back(std::move(res));
                        }
                    } catch (...)
                    {}
                    co_return;
                };

                // Счётчик активных воркеров; shared_ptr продлевает его жизнь до завершения последнего воркера, даже если родительская корутина отменится раньше
                auto remaining_workers = std::make_shared<size_t>(effective_workers);
                // Таймер-барьер ожидания; shared_ptr защищает от обращения к уничтоженному таймеру (use-after-free) при внешней отмене корутины
                auto wait_timer = std::make_shared<asio::steady_timer>(executor_);
                //Инициализируем таймер бесконечностью
                wait_timer->expires_at(std::chrono::steady_clock::time_point::max());

                //Пока все воркеры не запущены
                for (size_t i = 0; i < effective_workers; ++i)
                {
                    // Запускаем detached-корутину для одного воркера в планировщике executor_
                    asio::co_spawn(executor_,
                                   [&worker, &total_results, remaining_workers, wait_timer]() -> asio::awaitable<void>
                                   {

                                       co_await worker(total_results);
                                       // Уменьшаем счётчик активных воркеров; если это был последний воркер, отменяем бесконечный таймер, чтобы разбудить execute_parallel_commands
                                       if (--(*remaining_workers) == 0)
                                       {
                                           //Отменить таймер
                                           wait_timer->cancel();
                                       }
                                       co_return;
                                   }, asio::detached);
                }
                if (*remaining_workers > 0)
                {
                    boost::system::error_code ec;
                    //Заснуть, пока последний воркер не отменил таймер
                    co_await wait_timer->async_wait(asio::redirect_error(asio::use_awaitable, ec));
                }
                co_return total_results;
            }

    };
}// namespace net_discovery

#endif //TEST_TELNET_SSH_SOLUTION_TELNETWORKERPOOL_H
