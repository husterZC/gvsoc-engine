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

#include <vp/vp.hpp>
#include <vp/power/power_hook.hpp>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <spawn.h>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_set>

extern char **environ;

namespace
{
    constexpr const char *ProtocolName = "gvsoc-power-hook";
    constexpr int ProtocolVersion = 1;

    std::string config_string(js::Config *config, const std::string &name,
        const std::string &default_value)
    {
        js::Config *value = config == nullptr ? nullptr : config->get(name);
        return value == nullptr ? default_value : value->get_str();
    }

    int64_t config_int(js::Config *config, const std::string &name, int64_t default_value)
    {
        js::Config *value = config == nullptr ? nullptr : config->get(name);
        return value == nullptr ? default_value : value->get_int();
    }
}


vp::PowerHook::PowerHook(vp::Block *top, js::Config *gvsoc_config, bool power_enabled)
    : top(top), power_enabled(power_enabled)
{
    js::Config *config = gvsoc_config == nullptr ? nullptr : gvsoc_config->get("power_hook");
    if (config == nullptr)
    {
        return;
    }

    this->executable = config_string(config, "executable", "");
    if (this->executable.empty())
    {
        return;
    }

    this->enabled = true;
    this->config_file = config_string(config, "config_file", "");
    this->interval_ps = config_int(config, "interval_ps", 100000000);
    this->request_file = config_string(config, "request_file", "power_hook_request.json");
    this->response_file = config_string(config, "response_file", "power_hook_response.json");
    this->trace_file = config_string(config, "trace_file", "power_hook_trace.jsonl");

    this->event = new vp::TimeEvent(this->top, vp::PowerHook::event_handler);
    this->event->get_args()[0] = this;
}


vp::PowerHook::~PowerHook()
{
    if (this->trace_stream != nullptr)
    {
        fclose(this->trace_stream);
    }
    delete this->event;
}


void vp::PowerHook::start()
{
    if (!this->enabled || this->started)
    {
        return;
    }

    if (!this->power_enabled)
    {
        this->fail("power modeling is disabled; enable it with --power");
    }
    if (this->interval_ps <= 0)
    {
        this->fail("interval_ps must be greater than zero");
    }
    if (this->config_file.empty())
    {
        this->fail("config_file must identify the architecture-side hook configuration");
    }
    if (this->request_file.empty() || this->response_file.empty())
    {
        this->fail("request_file and response_file must not be empty");
    }
    if (this->request_file == this->response_file)
    {
        this->fail("request_file and response_file must be different");
    }

    if (!this->trace_file.empty())
    {
        this->trace_stream = fopen(this->trace_file.c_str(), "w");
        if (this->trace_stream == nullptr)
        {
            this->fail("cannot open trace_file '" + this->trace_file + "': " +
                std::strerror(errno));
        }
    }

    this->initialize();
    this->last_timestamp_ps = this->top->time.get_time();
    this->started = true;
    this->event->enqueue(this->interval_ps);
}


void vp::PowerHook::close()
{
    if (!this->enabled || !this->started || this->closed)
    {
        return;
    }

    this->closed = true;
    this->event->cancel();

    int64_t now = this->top->time.get_time();
    this->exchange("final", this->last_timestamp_ps, now, false);
    this->last_timestamp_ps = now;

    if (this->trace_stream != nullptr)
    {
        fclose(this->trace_stream);
        this->trace_stream = nullptr;
    }
}


void vp::PowerHook::initialize()
{
    std::vector<PowerSample> no_samples;
    this->write_request("init", 0, 0, no_samples);
    this->trace_request("init", 0, 0, no_samples);
    this->invoke("init");

    std::vector<TemperatureUpdate> updates = this->read_response("init", true);
    if (updates.empty())
    {
        this->fail("init response must declare at least one component temperature");
    }

    for (const TemperatureUpdate &update : updates)
    {
        size_t index = this->components.size();
        this->component_indices.emplace(update.path, index);
        this->components.push_back({update.path, update.block, 0.0, 0.0});
    }

    this->apply_temperatures(updates);

    for (Component &component : this->components)
    {
        component.block->power.get_total_energy(
            &component.previous_dynamic_energy, &component.previous_leakage_energy);
    }
}


void vp::PowerHook::event_handler(vp::Block *__this, vp::TimeEvent *event)
{
    PowerHook *_this = static_cast<PowerHook *>(event->get_args()[0]);

    try
    {
        int64_t now = __this->time.get_time();
        _this->exchange("update", _this->last_timestamp_ps, now, true);
        _this->last_timestamp_ps = now;
        event->enqueue(_this->interval_ps);
    }
    catch (const std::exception &error)
    {
        __this->get_trace()->fatal("Power hook failed: %s\n", error.what());
    }
}


void vp::PowerHook::exchange(const std::string &phase, int64_t window_start_ps,
    int64_t window_end_ps, bool apply_response)
{
    int64_t duration_ps = window_end_ps - window_start_ps;
    if (duration_ps < 0)
    {
        this->fail("power window has a negative duration");
    }

    std::vector<PowerSample> samples;
    if (duration_ps > 0)
    {
        samples = this->sample_power(duration_ps);
    }

    this->write_request(phase, window_start_ps, window_end_ps, samples);
    this->trace_request(phase, window_start_ps, window_end_ps, samples);
    this->invoke(phase);

    std::vector<TemperatureUpdate> updates = this->read_response(phase, false);
    if (apply_response)
    {
        this->apply_temperatures(updates);
    }
}


std::vector<vp::PowerHook::PowerSample> vp::PowerHook::sample_power(int64_t duration_ps)
{
    std::vector<PowerSample> samples;
    samples.reserve(this->components.size());

    // Read every component before any returned temperature can be applied.
    for (Component &component : this->components)
    {
        double dynamic_energy;
        double leakage_energy;
        component.block->power.get_total_energy(&dynamic_energy, &leakage_energy);

        double dynamic_delta = dynamic_energy - component.previous_dynamic_energy;
        double leakage_delta = leakage_energy - component.previous_leakage_energy;
        if (!std::isfinite(dynamic_energy) || !std::isfinite(leakage_energy) ||
            !std::isfinite(component.block->power.get_temperature()))
        {
            this->fail("non-finite power-model state for component '" +
                component.path + "'");
        }
        if (dynamic_delta < -1.0e-9 || leakage_delta < -1.0e-9)
        {
            this->fail("non-monotonic total energy for component '" + component.path + "'");
        }

        dynamic_delta = std::max(0.0, dynamic_delta);
        leakage_delta = std::max(0.0, leakage_delta);
        component.previous_dynamic_energy = dynamic_energy;
        component.previous_leakage_energy = leakage_energy;

        PowerSample sample;
        sample.path = component.path;
        sample.dynamic_w = dynamic_delta / static_cast<double>(duration_ps);
        sample.leakage_w = leakage_delta / static_cast<double>(duration_ps);
        sample.temperature_c = component.block->power.get_temperature();
        samples.push_back(sample);
    }

    return samples;
}


std::vector<vp::PowerHook::TemperatureUpdate> vp::PowerHook::read_response(
    const std::string &phase, bool initial)
{
    js::Config *response = js::import_config_from_file(this->response_file);
    if (response == nullptr)
    {
        this->fail("cannot parse response_file '" + this->response_file + "'");
    }

    js::Config *protocol = response->get("protocol");
    if (protocol == nullptr ||
        protocol->get_child_str("name") != ProtocolName ||
        protocol->get_child_int("version") != ProtocolVersion)
    {
        this->fail("response has an incompatible protocol name or version");
    }
    if (response->get_child_str("phase") != phase)
    {
        this->fail("response phase does not match request phase '" + phase + "'");
    }
    js::Config *temperature_unit = response->get("temperature_unit");
    if (temperature_unit == nullptr || temperature_unit->get_str() != "celsius")
    {
        this->fail("response temperature_unit must be 'celsius'");
    }

    js::Config *temperatures = response->get("temperatures");
    if (temperatures == nullptr)
    {
        if (initial)
        {
            this->fail("init response is missing temperatures");
        }
        return {};
    }

    std::vector<TemperatureUpdate> updates;
    std::unordered_set<std::string> seen;
    for (js::Config *entry : temperatures->get_elems())
    {
        js::Config *path_config = entry->get("path");
        js::Config *temperature_config = entry->get("temperature_c");
        if (path_config == nullptr || temperature_config == nullptr)
        {
            this->fail("every response temperature needs path and temperature_c");
        }

        std::string path = normalize_path(path_config->get_str());
        double temperature_c = temperature_config->get_double();
        if (!std::isfinite(temperature_c))
        {
            this->fail("non-finite temperature for component '" + path + "'");
        }
        if (temperature_c <= -273.15)
        {
            this->fail("temperature is at or below absolute zero for component '" +
                path + "'");
        }
        if (!seen.insert(path).second)
        {
            this->fail("duplicate temperature for component '" + path + "'");
        }

        vp::Block *block = nullptr;
        if (initial)
        {
            block = this->top->get_block_from_path(split_path(path));
            if (block == nullptr)
            {
                this->fail("cannot resolve component path '" + path + "'");
            }
        }
        else
        {
            auto index = this->component_indices.find(path);
            if (index == this->component_indices.end())
            {
                this->fail("response contains undeclared component path '" + path + "'");
            }
            block = this->components[index->second].block;
        }

        double voltage_v = -1.0;
        js::Config *voltage_config = entry->get("voltage_v");
        if (voltage_config != nullptr)
        {
            voltage_v = voltage_config->get_double();
            if (!initial || !std::isfinite(voltage_v) || voltage_v <= 0.0)
                this->fail("voltage_v must be finite, positive, and only supplied at initialization");
        }
        updates.push_back({path, block, temperature_c, voltage_v});
    }

    return updates;
}


void vp::PowerHook::apply_temperatures(std::vector<TemperatureUpdate> &updates)
{
    // A parent update is recursive. Apply shallow paths first so a later,
    // more-specific child value deterministically wins.
    std::sort(updates.begin(), updates.end(),
        [](const TemperatureUpdate &left, const TemperatureUpdate &right)
        {
            size_t left_depth = path_depth(left.path);
            size_t right_depth = path_depth(right.path);
            if (left_depth != right_depth)
            {
                return left_depth < right_depth;
            }
            return left.path < right.path;
        });

    for (const TemperatureUpdate &update : updates)
    {
        if (update.voltage_v > 0.0) update.block->power.voltage_set_all(update.voltage_v);
        update.block->power.temperature_set_all(update.temperature_c);
    }
}


void vp::PowerHook::invoke(const std::string &phase)
{
    if (unlink(this->response_file.c_str()) != 0 && errno != ENOENT)
    {
        this->fail("cannot remove stale response_file '" + this->response_file + "': " +
            std::strerror(errno));
    }

    std::vector<std::string> arguments = {
        this->executable,
        "--phase", phase,
        "--request", this->request_file,
        "--response", this->response_file,
        "--config", this->config_file,
    };
    std::vector<char *> argv;
    argv.reserve(arguments.size() + 1);
    for (std::string &argument : arguments)
    {
        argv.push_back(argument.data());
    }
    argv.push_back(nullptr);

    pid_t pid;
    int spawn_status = posix_spawnp(
        &pid, this->executable.c_str(), nullptr, nullptr, argv.data(), environ);
    if (spawn_status != 0)
    {
        this->fail("cannot execute '" + this->executable + "': " +
            std::strerror(spawn_status));
    }

    int status;
    while (waitpid(pid, &status, 0) < 0)
    {
        if (errno != EINTR)
        {
            this->fail("waitpid failed for hook executable: " +
                std::string(std::strerror(errno)));
        }
    }

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
    {
        std::string detail = WIFSIGNALED(status)
            ? "signal " + std::to_string(WTERMSIG(status))
            : "status " + std::to_string(WEXITSTATUS(status));
        this->fail("hook executable failed during phase '" + phase + "' (" + detail + ")");
    }
    if (access(this->response_file.c_str(), R_OK) != 0)
    {
        this->fail("hook executable did not create response_file '" +
            this->response_file + "'");
    }
}


void vp::PowerHook::write_request(const std::string &phase, int64_t window_start_ps,
    int64_t window_end_ps, const std::vector<PowerSample> &samples)
{
    std::string temporary = this->request_file + ".tmp";
    FILE *stream = fopen(temporary.c_str(), "w");
    if (stream == nullptr)
    {
        this->fail("cannot open temporary request file '" + temporary + "': " +
            std::strerror(errno));
    }

    this->write_request_json(stream, phase, window_start_ps, window_end_ps, samples);
    bool write_failed = fflush(stream) != 0;
    if (!write_failed)
    {
        write_failed = fsync(fileno(stream)) != 0;
    }
    if (fclose(stream) != 0)
    {
        write_failed = true;
    }
    if (write_failed)
    {
        unlink(temporary.c_str());
        this->fail("cannot flush request file '" + temporary + "'");
    }
    if (rename(temporary.c_str(), this->request_file.c_str()) != 0)
    {
        this->fail("cannot publish request_file '" + this->request_file + "': " +
            std::strerror(errno));
    }
}


void vp::PowerHook::trace_request(const std::string &phase, int64_t window_start_ps,
    int64_t window_end_ps, const std::vector<PowerSample> &samples)
{
    if (this->trace_stream == nullptr)
    {
        return;
    }

    this->write_request_json(
        this->trace_stream, phase, window_start_ps, window_end_ps, samples);
    if (fflush(this->trace_stream) != 0)
    {
        this->fail("cannot flush trace_file '" + this->trace_file + "'");
    }
}


void vp::PowerHook::write_request_json(FILE *stream, const std::string &phase,
    int64_t window_start_ps, int64_t window_end_ps,
    const std::vector<PowerSample> &samples)
{
    fprintf(stream,
        "{\"protocol\":{\"name\":\"%s\",\"version\":%d},"
        "\"phase\":\"%s\",\"temperature_unit\":\"celsius\","
        "\"config_file\":\"%s\",\"window\":{\"start_ps\":%" PRId64
        ",\"end_ps\":%" PRId64 "},"
        "\"components\":[",
        ProtocolName, ProtocolVersion, json_escape(phase).c_str(),
        json_escape(this->config_file).c_str(), window_start_ps, window_end_ps);

    for (size_t index = 0; index < samples.size(); index++)
    {
        const PowerSample &sample = samples[index];
        if (index != 0)
        {
            fputc(',', stream);
        }
        fprintf(stream,
            "{\"path\":\"%s\",\"scope\":\"subtree\","
            "\"dynamic_w\":%.17g,\"leakage_w\":%.17g,\"total_w\":%.17g,"
            "\"temperature_c\":%.17g}",
            json_escape(sample.path).c_str(), sample.dynamic_w, sample.leakage_w,
            sample.dynamic_w + sample.leakage_w, sample.temperature_c);
    }
    fputs("]}\n", stream);
}


std::vector<std::string> vp::PowerHook::split_path(const std::string &path)
{
    std::vector<std::string> result;
    std::string current;
    for (char character : path)
    {
        if (character == '/')
        {
            if (!current.empty())
            {
                result.push_back(current);
                current.clear();
            }
        }
        else
        {
            current += character;
        }
    }
    if (!current.empty())
    {
        result.push_back(current);
    }
    return result;
}


std::string vp::PowerHook::normalize_path(const std::string &path)
{
    if (path.size() < 2 || path.front() != '/' || path.back() == '/' ||
        path.find("//") != std::string::npos)
    {
        throw std::invalid_argument(
            "component path must be absolute and canonical");
    }

    std::vector<std::string> parts = split_path(path);

    std::string result;
    for (const std::string &part : parts)
    {
        if (part == "." || part == ".." || part == "*" || part == "**")
        {
            throw std::invalid_argument(
                "component path must be exact and must not contain '.', '..', or wildcards");
        }
        result += "/" + part;
    }
    return result;
}


std::string vp::PowerHook::json_escape(const std::string &value)
{
    std::string result;
    for (unsigned char character : value)
    {
        switch (character)
        {
            case '"': result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\b': result += "\\b"; break;
            case '\f': result += "\\f"; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default:
                if (character < 0x20)
                {
                    char escaped[7];
                    snprintf(escaped, sizeof(escaped), "\\u%04x", character);
                    result += escaped;
                }
                else
                {
                    result += static_cast<char>(character);
                }
        }
    }
    return result;
}


size_t vp::PowerHook::path_depth(const std::string &path)
{
    return split_path(path).size();
}


[[noreturn]] void vp::PowerHook::fail(const std::string &message)
{
    throw std::runtime_error("power hook: " + message);
}
