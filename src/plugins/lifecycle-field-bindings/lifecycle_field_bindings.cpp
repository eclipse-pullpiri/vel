/*******************************************************************************
 * Copyright (c) 2026 Contributors to the Eclipse Foundation
 *
 * See the NOTICE file(s) distributed with this work for additional
 * information regarding copyright ownership.
 *
 * This program and the accompanying materials are made available under the
 * terms of the Apache License Version 2.0 which is available at
 * https://www.apache.org/licenses/LICENSE-2.0
 *
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

//
// LifecycleFieldBindings: the Lifecycle realization of IStateFieldBindingProvider
// (lifecycle-collector-design.md Sections 2.3 and 2.4), built as the shared library
// liblifecycle-field-bindings.so and loaded by the VEL core's PluginLoader (kind: plugin).
//
// It owns the S-CORE mw::com connection through ILmControl and uses only its read-only API:
//   push: register_run_target_activation_callback() -> one immutable snapshot per completed
//                                                      Run Target activation
//   pull: get_active_run_target()                   -> the Run Target already active at start-up
// activate_run_target() is a control call and is never used: VEL only observes.
//
// Every activation becomes ONE immutable snapshot of RAW native values (field name -> value).
// BeginCycle() latches the oldest pending snapshot and every ReadField() of that cycle reads
// from it, so one raw record never mixes two events. Nothing is converted here: value conversion
// belongs to the shared ConfigDrivenStateMapper. A field the Launch Manager cannot provide is
// absent; ILmControl exposes only the active Run Target, so per-process state, pid and
// supervision fields are not provided.
//
// Settings (plugin.settings of lifecycle-collector.yaml plus host values):
//   mw_com_config        path of the mw::com service instance manifest (required)
//   instance_specifier   default "StateManager/LaunchManager/Instance"
//   vel.resource_id      required, configured identity of the node
//   vel.input_queue_depth  default 256
//
// source_id is not a setting: it is the identifier of the S-CORE module this plugin binds
// ("score-lifecycle"), which is a different value from the collector's source_ref
// ("score.lifecycle").
//
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "score/mw/com/runtime.h"
#include "score/mw/lifecycle/ilm_control.hpp"
#include "score/string_manipulation/arguments/arguments.h"

#include "vel/plugin_sdk.hpp"

namespace
{

using score::mw::lifecycle::ILmControl;
using score::mw::lifecycle::RunTargetActivationSource;
using score::mw::lifecycle::RunTargetName;

constexpr const char* kDefaultInstanceSpecifier = "StateManager/LaunchManager/Instance";

/// source_id written into every record: the identifier of the S-CORE module this plugin binds.
constexpr const char* kSourceId = "score-lifecycle";

/// Fields of score-lifecycle-state-v1.0.0 this provider can supply from ILmControl.
const std::vector<std::string> kFieldNames{"message_id", "source_id", "resource_id", "timestamp_ns", "run_target"};

std::uint64_t NowNs()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
}

std::string NewUuidV4()
{
    static std::mutex mutex;
    // Seeded from 256 bits: a single random_device() value is only 32 bits, which would make
    // message ids of two collectors started together collide far too easily.
    static std::mt19937_64 rng = [] {
        std::random_device device;
        std::seed_seq seed{device(), device(), device(), device(), device(), device(), device(), device()};
        return std::mt19937_64{seed};
    }();
    std::uint64_t hi = 0;
    std::uint64_t lo = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        hi = rng();
        lo = rng();
    }
    hi = (hi & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;  // version 4
    lo = (lo & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;  // RFC 4122 variant
    char buffer[37];
    std::snprintf(buffer, sizeof(buffer), "%08x-%04x-%04x-%04x-%012llx", static_cast<unsigned>(hi >> 32),
                  static_cast<unsigned>((hi >> 16) & 0xFFFF), static_cast<unsigned>(hi & 0xFFFF),
                  static_cast<unsigned>(lo >> 48), static_cast<unsigned long long>(lo & 0xFFFFFFFFFFFFULL));
    return buffer;
}

class LifecycleFieldBindings final : public vel::sdk::FieldBindingProvider
{
  public:
    using Snapshot = std::map<std::string, std::string>;

    LifecycleFieldBindings(std::string resource_id, std::string mw_com_config, std::string instance_specifier,
                           std::size_t queue_depth, vel::sdk::Logger log)
        : resource_id_(std::move(resource_id)),
          mw_com_config_(std::move(mw_com_config)),
          instance_specifier_(std::move(instance_specifier)),
          queue_depth_(queue_depth),
          log_(log)
    {
    }

    ~LifecycleFieldBindings() override { Stop(); }

    std::vector<std::string> FieldNames() const override { return kFieldNames; }

    std::optional<std::string> ReadField(std::string_view name) const override
    {
        const auto it = current_.find(std::string{name});
        if (it == current_.end())
        {
            return std::nullopt;
        }
        return it->second;
    }

    bool Subscribe(std::function<void()> on_update) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        on_update_ = std::move(on_update);
        return true;  // event-driven: Run Target activations are pushed
    }

    std::optional<vel::sdk::StartError> Start() override
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (started_)
            {
                return std::nullopt;
            }
        }

        // mw::com runtime: one per process; a retried Start() reuses it.
        InitializeRuntimeOnce();

        log_.Info("source_connecting", "ILmControl::Create(" + instance_specifier_ + ")");
        auto created = ILmControl::Create(instance_specifier_);
        if (!created.has_value())
        {
            std::ostringstream reason;
            reason << "ILmControl::Create('" << instance_specifier_ << "') failed: " << created.error()
                   << " (is the Launch Manager running and offering the service?)";
            return vel::sdk::StartError{VEL_ERR_SOURCE_UNAVAILABLE, reason.str()};
        }
        auto lm_control = std::move(created).value();
        ILmControl* const control = lm_control.get();

        {
            std::lock_guard<std::mutex> lock(mutex_);
            lm_control_ = std::move(lm_control);
            started_ = true;  // set before registering, so no activation event is dropped
            activation_seen_ = false;
        }

        const auto registered = control->register_run_target_activation_callback(
            [this](RunTargetActivationSource source, RunTargetName run_target) {
                OnRunTargetActivated(source, run_target.as_string_view());
            });
        if (!registered.has_value())
        {
            std::ostringstream reason;
            reason << "register_run_target_activation_callback failed: " << registered.error();
            AbortStart();
            return vel::sdk::StartError{VEL_ERR_SOURCE_UNAVAILABLE, reason.str()};
        }
        log_.Info("source_connected", "run target activation callback registered");

        // PULL path: report the Run Target that is already active, because no activation event
        // announces it. Skipped when an activation callback has already supplied one.
        auto active = control->get_active_run_target();
        if (active.has_value())
        {
            Enqueue("start-up pull", std::string{active.value().as_string_view()}, true);
        }
        else
        {
            bool activation_seen = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                activation_seen = activation_seen_;
            }
            std::ostringstream reason;
            reason << "get_active_run_target() failed: " << active.error();
            if (!activation_seen)
            {
                // No event announces an already-active Run Target, so without the pull its state
                // could stay unreported. Fail the start so the host can retry it. An activation that
                // arrives while the connection is released stays queued for the retry.
                AbortStart();
                return vel::sdk::StartError{VEL_ERR_SOURCE_UNAVAILABLE, reason.str()};
            }
            // An activation callback already supplied the Run Target: the pull adds nothing.
            log_.Warn("run_target_unavailable", reason.str() + "; activation already received");
        }
        return std::nullopt;
    }

    void Stop() override
    {
        std::unique_ptr<ILmControl> lm_control;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // The host calls Stop() after a failed Start() (PluginProvider::start). AbortStart()
            // has already released the connection, so this returns here and keeps the events
            // queued during the failed attempt for the retry.
            if (!started_ && !lm_control_)
            {
                return;
            }
            started_ = false;   // Enqueue drops events from here on
            queue_.clear();     // a real stop of a started provider discards its pending events
            lm_control = std::move(lm_control_);
        }
        lm_control.reset();     // outside the lock: may wait for callbacks in flight
        log_.Info("source_disconnected", "LmControl connection released");
    }

    bool BeginCycle() override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty())
        {
            return false;
        }
        current_ = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }

    bool HasPending() const override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return !queue_.empty();
    }

    std::uint64_t TakeDroppedEvents() override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto dropped = dropped_;
        dropped_ = 0;
        return dropped;
    }

    std::uint64_t ReceivedEvents() const override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return received_;
    }

  private:
    /// Releases the connection after a failed Start() without discarding queued events. The
    /// connection is released first, while `started_` is still set: this waits for callbacks in
    /// flight, and each of them still enqueues its event. The host retries Start(); the queued
    /// events keep their original observation time and precede the retry's start-up pull.
    void AbortStart()
    {
        std::unique_ptr<ILmControl> lm_control;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            lm_control = std::move(lm_control_);
        }
        lm_control.reset();  // outside the lock: may wait for callbacks in flight
        {
            std::lock_guard<std::mutex> lock(mutex_);
            started_ = false;
        }
        log_.Info("source_disconnected", "LmControl connection released");
    }

    void InitializeRuntimeOnce()
    {
        static std::once_flag once;
        std::call_once(once, [this] {
            const std::string flag = "--service_instance_manifest";
            const char* argv[] = {"vel-collector", flag.c_str(), mw_com_config_.c_str()};
            score::mw::com::runtime::InitializeRuntime(
                score::string_manipulation::GetArguments(3, const_cast<const char**>(argv)));
            log_.Info("mw_com_initialized", "manifest=" + mw_com_config_);
        });
    }

    /// Push path: invoked from the mw::com callback thread when a Run Target activation completes.
    void OnRunTargetActivated(RunTargetActivationSource source, std::string_view run_target)
    {
        // This runs on an mw::com thread, outside the SDK's exception guard: nothing may unwind
        // into the middleware (for example std::bad_alloc while building the snapshot).
        try
        {
            std::ostringstream origin;
            origin << source;
            Enqueue(origin.str(), std::string{run_target}, false);
        }
        catch (const std::exception& e)
        {
            log_.Error("run_target_callback_failed", std::string{"activation event lost: "} + e.what());
        }
        catch (...)
        {
            log_.Error("run_target_callback_failed", "activation event lost: unknown exception");
        }
    }

    /// Builds one immutable snapshot of raw values, queues it and wakes the collector thread.
    /// `only_if_none_received` makes the start-up pull a no-op once an activation was reported
    /// since the last Start().
    void Enqueue(const std::string& origin, const std::string& run_target, bool only_if_none_received)
    {
        Snapshot snapshot;
        snapshot["message_id"] = NewUuidV4();
        snapshot["source_id"] = kSourceId;
        snapshot["resource_id"] = resource_id_;
        // Plugin observation time: ILmControl provides no event timestamp, so this is when the
        // callback or the start-up pull was handled, not when the activation occurred.
        snapshot["timestamp_ns"] = std::to_string(NowNs());
        snapshot["run_target"] = run_target;

        const std::string message_id = snapshot["message_id"];
        std::function<void()> wake;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!started_ || (only_if_none_received && activation_seen_))
            {
                return;
            }
            if (queue_.size() >= queue_depth_)
            {
                ++dropped_;
                log_.Warn("event_dropped_queue_full",
                          "msg_id=" + message_id + " queue_depth=" + std::to_string(queue_depth_));
                return;
            }
            queue_.push_back(std::move(snapshot));
            ++received_;
            activation_seen_ = true;
            wake = on_update_;
        }
        log_.Info("run_target_received",
                  "msg_id=" + message_id + " run_target=" + run_target + " origin=" + origin);
        if (wake)
        {
            wake();
        }
    }

    std::string resource_id_;
    std::string mw_com_config_;
    std::string instance_specifier_;
    std::size_t queue_depth_;
    vel::sdk::Logger log_;

    mutable std::mutex mutex_;
    std::unique_ptr<ILmControl> lm_control_;
    std::deque<Snapshot> queue_;
    std::function<void()> on_update_;
    std::uint64_t dropped_{0};
    std::uint64_t received_{0};
    bool started_{false};
    bool activation_seen_{false};  // an event was queued since the last Start()

    Snapshot current_;  // collector thread only
};

std::unique_ptr<vel::sdk::FieldBindingProvider> Make(const vel::sdk::Settings& settings, std::string& error)
{
    const std::string resource_id = settings.Get("vel.resource_id");
    if (resource_id.empty())
    {
        // resource_id is a required identity field: configuration, never derived from the OS.
        error = "[1001] vel.resource_id is empty; set spec.resourceId in the collector config";
        return nullptr;
    }
    const std::string mw_com_config = settings.Get("mw_com_config");
    if (mw_com_config.empty())
    {
        error = "[1001] plugin setting 'mw_com_config' (mw::com service instance manifest path) is missing";
        return nullptr;
    }
    std::size_t queue_depth = 256;
    const std::string depth_text = settings.Get("vel.input_queue_depth", "256");
    try
    {
        std::size_t consumed = 0;
        const long parsed = std::stol(depth_text, &consumed);
        if (parsed <= 0 || consumed != depth_text.size())
        {
            throw std::invalid_argument("not positive");
        }
        queue_depth = static_cast<std::size_t>(parsed);
    }
    catch (const std::exception&)
    {
        error = "[1001] vel.input_queue_depth '" + depth_text + "' is not a positive integer";
        return nullptr;
    }
    return std::make_unique<LifecycleFieldBindings>(resource_id, mw_com_config,
                                                    settings.Get("instance_specifier", kDefaultInstanceSpecifier),
                                                    queue_depth, settings.log);
}

}  // namespace

VEL_DEFINE_PLUGIN(Make)
