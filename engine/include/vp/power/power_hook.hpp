/*
 * Copyright (C) 2026 ETH Zurich and University of Bologna
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace js
{
    class Config;
}

namespace vp
{
    class Block;
    class TimeEvent;

    /**
     * @brief Periodic, architecture-neutral power/temperature exchange
     *
     * PowerHook invokes a user-provided executable directly (never through a
     * shell). The executable declares the component subtrees to monitor in its
     * init response. Every configured interval, the hook receives average
     * dynamic and leakage power derived from never-reset energy counters and
     * returns component temperatures in degrees Celsius.
     *
     * Geometry generation and thermal-simulator details intentionally stay on
     * the executable side of the versioned JSON protocol.
     */
    class PowerHook
    {
    public:
        PowerHook(vp::Block *top, js::Config *gvsoc_config, bool power_enabled);
        ~PowerHook();

        bool is_enabled() const { return this->enabled; }
        void start();
        void close();

    private:
        struct Component
        {
            std::string path;
            vp::Block *block = nullptr;
            double previous_dynamic_energy = 0.0;
            double previous_leakage_energy = 0.0;
        };

        struct PowerSample
        {
            std::string path;
            double dynamic_w = 0.0;
            double leakage_w = 0.0;
            double temperature_c = 0.0;
        };

        struct TemperatureUpdate
        {
            std::string path;
            vp::Block *block = nullptr;
            double temperature_c = 0.0;
            double voltage_v = -1.0;
        };

        static void event_handler(vp::Block *__this, vp::TimeEvent *event);

        void initialize();
        void exchange(const std::string &phase, int64_t window_start_ps,
            int64_t window_end_ps, bool apply_response);
        std::vector<PowerSample> sample_power(int64_t duration_ps);
        std::vector<TemperatureUpdate> read_response(const std::string &phase,
            bool initial);
        void apply_temperatures(std::vector<TemperatureUpdate> &updates);
        void invoke(const std::string &phase);
        void write_request(const std::string &phase, int64_t window_start_ps,
            int64_t window_end_ps, const std::vector<PowerSample> &samples);
        void write_request_json(FILE *stream, const std::string &phase,
            int64_t window_start_ps, int64_t window_end_ps,
            const std::vector<PowerSample> &samples);
        void trace_request(const std::string &phase, int64_t window_start_ps,
            int64_t window_end_ps, const std::vector<PowerSample> &samples);

        static std::vector<std::string> split_path(const std::string &path);
        static std::string normalize_path(const std::string &path);
        static std::string json_escape(const std::string &value);
        static size_t path_depth(const std::string &path);
        [[noreturn]] void fail(const std::string &message);

        vp::Block *top;
        vp::TimeEvent *event = nullptr;
        std::vector<Component> components;
        std::unordered_map<std::string, size_t> component_indices;

        bool enabled = false;
        bool power_enabled = false;
        bool started = false;
        bool closed = false;
        int64_t interval_ps = 0;
        int64_t last_timestamp_ps = 0;

        std::string executable;
        std::string config_file;
        std::string request_file;
        std::string response_file;
        std::string trace_file;
        FILE *trace_stream = nullptr;
    };
}
