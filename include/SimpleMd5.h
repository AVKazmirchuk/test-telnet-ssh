//
// Created by AKazmirchuk on 07.12.2026.
//

#ifndef TEST_TELNET_SSH_SOLUTION_SIMPLEMD5_H
#define TEST_TELNET_SSH_SOLUTION_SIMPLEMD5_H

#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace net_discovery {

    // Вычисляет 128-битный хэш MD5 (RFC 1321) от входной строки и возвращает его в виде 32-символьной hex-строки.
    // Используется для формирования криптографической подписи HTTP Digest Authentication без зависимости от OpenSSL
    inline std::string md5_hex(const std::string& input) {

        // Таблица циклических сдвигов по раундам (4 блока по 16 операций) и константы синусов (RFC 1321)
        static constexpr uint32_t s[64] = {
                7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
                4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
        };

        static constexpr uint32_t K[64] = {
                0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
                0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
                0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
                0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
                0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
                0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
                0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
                0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391
        };

        // Инициализация 4 регистров состояния MD5 и выравнивание входного сообщения по границе 512 бит (64 байта):
        // добавляем бит '1' (0x80), дополняем нулями до 56 байт по модулю 64 и дописываем исходную длину в битах (little-endian)
        uint32_t a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;

        std::string msg = input;

        //Запоминаем исходную длину в битах
        uint64_t bit_len = static_cast<uint64_t>(msg.size()) * 8;
        //Дописываем одиночный бит 1
        msg.push_back(static_cast<char>(0x80));

        //Добиваем нулями до остатка 56 байт
        while ((msg.size() % 64) != 56) msg.push_back('\0');

        //Дописываем исходную длину в битах (8 байт, little-endian)
        for (int i = 0; i < 8; ++i) msg.push_back(static_cast<char>((bit_len >> (8 * i)) & 0xFF));

        //
        auto rotl = [](uint32_t x, uint32_t c) { return (x << c) | (x >> (32 - c)); };

        // Основной цикл сжатия: разбиваем сообщение на чанки по 512 бит (16 слов по 32 бита) и прогоняем 64 раунда перемешивания
        for (size_t offset = 0; offset < msg.size(); offset += 64) {

            uint32_t M[16];

            //Нарезка на 16 слов. Текущие 64 байта копируются в массив uint32_t M[16] (то есть 16 чисел по 32 бита)
            std::memcpy(M, msg.data() + offset, 64);
            //Копирование рабочих переменных
            uint32_t A = a0, B = b0, C = c0, D = d0;

            //На каждом шаге i от 0 до 63 выбирается своя нелинейная побитовая функция F и индекс слова g из массива M[16]
            for (uint32_t i = 0; i < 64; ++i) {

                uint32_t F = 0, g = 0;
                //Побитовый мультиплексор («если бит в B равен 1, берём бит из C, иначе из D»). Слова M[g] берутся по порядку: 0, 1, 2, ... 15
                if (i < 16) { F = (B & C) | ((~B) & D); g = i; }
                //Слова перемешиваются с шагом 5
                else if (i < 32) { F = (D & B) | ((~D) & C); g = (5 * i + 1) % 16; }
                //Обычный XOR трёх регистров
                else if (i < 48) { F = B ^ C ^ D; g = (3 * i + 5) % 16; }
                else { F = C ^ (B | (~D)); g = (7 * i) % 16; }
                //Сложение, циклический сдвиг и сдвиг регистров
                F = F + A + K[i] + M[g];
                //Полученная сумма циклически сдвигается влево
                A = D; D = C; C = B; B = B + rotl(F, s[i]);
            }

            //Прибавление результата к аккумулятору
            a0 += A; b0 += B; c0 += C; d0 += D;
        }

        // Конвертируем итоговые 16 байт дайджеста в строку из 32 шестнадцатеричных символов в нижнем регистре
        uint32_t digest[4] = {a0, b0, c0, d0};
        char hex[33];
        for (int i = 0; i < 16; ++i) {
            std::snprintf(hex + i * 2, 3, "%02x", reinterpret_cast<uint8_t*>(digest)[i]);
        }
        return std::string(hex, 32);
    }

} // namespace net_discovery

#endif //TEST_TELNET_SSH_SOLUTION_SIMPLEMD5_H
