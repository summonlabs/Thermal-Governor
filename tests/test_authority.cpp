// Thermal Governor — authority across restarts, incarnations and aggregation.
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "framework.hpp"
#include "governor_fixture.hpp"
#include "process_util.hpp"
#include "thermal_governor/persistence.hpp"

namespace {

using namespace thermal_governor;
using tg::GovernorFixture;

[[nodiscard]] ThermalDomainId domain_id(std::uint64_t value) {
    return ThermalDomainId{StrongId<ThermalDomainIdTag>{value}};
}

[[nodiscard]] ThermalDomainGeneration domain_generation(std::uint64_t value) {
    return ThermalDomainGeneration{StrongId<ThermalDomainGenerationTag>{value}};
}

[[nodiscard]] WorkerId worker_id(std::uint64_t value) {
    return WorkerId{StrongId<WorkerIdTag>{value}};
}

[[nodiscard]] WorkerBootId boot_id(std::uint64_t value) {
    return WorkerBootId{StrongId<WorkerBootIdTag>{value}};
}

[[nodiscard]] SubjectRef device_subject(std::uint64_t device, std::uint64_t generation = 1) {
    return SubjectRef::for_device(DeviceId{StrongId<DeviceIdTag>{device}},
                                  DeviceGeneration{StrongId<DeviceGenerationTag>{generation}});
}

[[nodiscard]] std::unique_ptr<GovernorFixture> create_with(GovernorConfig config) {
    auto fixture = std::make_unique<GovernorFixture>();
    config.clock = fixture->clock;
    auto created = ThermalGovernor::create(std::move(config));
    if (!created.has_value()) {
        return nullptr;
    }
    fixture->governor = std::move(created.value());
    return fixture;
}

[[nodiscard]] ThermalEvaluation evaluate(GovernorFixture& fixture, std::uint64_t domain = 1) {
    auto evaluation = fixture.governor->evaluate_domain(domain_id(domain));
    return evaluation.has_value() ? evaluation.value() : ThermalEvaluation{};
}

[[nodiscard]] ThermalPolicy next_policy(GovernorFixture& fixture) {
    auto policy =
        fixture.governor->get_policy(ThermalPolicyId{StrongId<ThermalPolicyIdTag>{1}});
    ThermalPolicy updated = policy.has_value() ? policy.value() : ThermalPolicy::make_default();
    updated.generation = ThermalPolicyGeneration{
        StrongId<ThermalPolicyGenerationTag>{updated.generation.value() + 1}};
    return updated;
}

/// A domain over several devices, or over whatever subjects are given.
[[nodiscard]] ThermalDomainDefinition group(std::uint64_t id, std::vector<SubjectRef> subjects,
                                            AggregationRule rule) {
    ThermalDomainDefinition definition;
    definition.id = domain_id(id);
    definition.generation = domain_generation(1);
    definition.type = ThermalDomainType::NODE;
    definition.label = Label{"group"};
    definition.provenance = Provenance::SYNTHETIC;
    definition.policy = ThermalPolicyId{StrongId<ThermalPolicyIdTag>{1}};
    definition.aggregation = rule;
    for (const auto& subject : subjects) {
        DomainMember member;
        member.subject = subject;
        definition.members.push_back(member);
    }
    return definition;
}

[[nodiscard]] CouplingRelation edge(std::uint64_t id, std::uint64_t source,
                                    std::uint64_t destination) {
    CouplingRelation relation;
    relation.id = CouplingId{StrongId<CouplingIdTag>{id}};
    relation.source = domain_id(source);
    relation.destination = domain_id(destination);
    relation.type = CouplingType::SYNTHETIC_COUPLING;
    relation.provenance = Provenance::SYNTHETIC;
    relation.generation = CouplingGeneration{StrongId<CouplingGenerationTag>{1}};
    return relation;
}

[[nodiscard]] Result<ActionId> authorize(GovernorFixture& fixture, MitigationIntent intent,
                                         std::uint64_t domain = 1) {
    MitigationIntentRecord record;
    record.intent = intent;
    return fixture.governor->authorize_mitigation(domain_id(domain), record, "authority test");
}

/// A new observation of a device, one step behind the fixture's numbering.
[[nodiscard]] ThermalEvidence observation(GovernorFixture& fixture, std::uint64_t device,
                                          double temperature, std::uint64_t domain = 1) {
    ++fixture.telemetry;
    ThermalEvidence evidence;
    evidence.evidence_id = EvidenceId{StrongId<EvidenceIdTag>{fixture.telemetry}};
    evidence.subject = device_subject(device);
    evidence.domain = domain_id(domain);
    evidence.domain_generation = domain_generation(1);
    evidence.temperature = DegreesCelsius{temperature};
    evidence.source = MeasurementSource::SYNTHETIC_MODEL;
    evidence.provenance = Provenance::SYNTHETIC;
    evidence.measurement_sequence = fixture.telemetry;
    evidence.telemetry_generation =
        TelemetryGeneration{StrongId<TelemetryGenerationTag>{fixture.telemetry}};
    evidence.coordinator_epoch = fixture.governor->epoch();
    evidence.measured_at = fixture.clock->now();
    return evidence;
}

[[nodiscard]] ActionResult result_for(const ThermalAction& action, bool succeeded) {
    ActionResult result;
    result.action_id = action.id;
    result.action_generation = action.generation;
    result.coordinator_epoch = action.authority.coordinator_epoch;
    result.worker_boot = action.authority.worker_boot;
    result.device_generation = action.authority.device_generation;
    result.domain_generation = action.authority.domain_generation;
    result.policy_generation = action.authority.policy_generation;
    result.telemetry_generation = action.authority.telemetry_generation;
    result.backend_succeeded = succeeded;
    return result;
}

/// Removes the durable file of a case on every way out of it.
struct StateFile {
    std::string path;
    explicit StateFile(const char* stem) : path(tg::unique_temp_path(stem)) {
        tg::remove_file(path);
    }
    ~StateFile() { tg::remove_file(path); }
};

void prepare(tg::Context& tg_ctx, GovernorFixture& fixture, std::uint64_t count = 1) {
    for (std::uint64_t i = 1; i <= count; ++i) {
        TG_STATUS_OK(fixture.add_device(i));
        TG_STATUS_OK(fixture.add_accelerator_domain(i, 1, i));
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Restarts
// ---------------------------------------------------------------------------

TG_CASE(authority, an_epoch_is_never_handed_out_twice) {
    const StateFile file("tg-authority-epoch");
    // No run saves anything itself, as after a crash: each epoch still has to
    // be durable by the time it is used.
    for (std::uint64_t run = 1; run <= 4; ++run) {
        auto fixture = GovernorFixture::create_with_state(file.path);
        TG_CHECK(fixture != nullptr);
        TG_STATUS_OK(fixture->governor->load_durable());
        TG_CHECK_EQ(fixture->governor->epoch().value(), run);
    }
}

TG_CASE(authority, a_new_action_does_not_replace_a_restored_one) {
    const StateFile file("tg-authority-actions");
    {
        auto fixture = GovernorFixture::create_with_state(file.path);
        TG_CHECK(fixture != nullptr);
        prepare(tg_ctx, *fixture);
        TG_OK(fixture->publish(1, 85.0));
        auto action = authorize(*fixture, MitigationIntent::REQUEST_CLOCK_REDUCTION);
        TG_OK(action);
        TG_OK(fixture->governor->cancel_action(action.value(), "kept for the record"));
        TG_STATUS_OK(fixture->governor->persist());
    }
    auto restarted = GovernorFixture::create_with_state(file.path);
    TG_CHECK(restarted != nullptr);
    TG_STATUS_OK(restarted->governor->load_durable());
    TG_OK(restarted->publish(1, 85.0));
    TG_OK(authorize(*restarted, MitigationIntent::REQUEST_CONCURRENCY_REDUCTION));
    const auto actions = restarted->governor->actions();
    TG_CHECK_EQ(actions.size(), std::size_t{2});
    TG_CHECK_EQ(actions.front().detail, std::string("kept for the record"));
}

TG_CASE(authority, a_domain_hierarchy_is_restored_in_any_order) {
    const StateFile file("tg-authority-tree");
    {
        auto fixture = GovernorFixture::create_with_state(file.path);
        TG_CHECK(fixture != nullptr);
        ThermalDomainDefinition rack =
            group(5, {}, AggregationRule::HOTTEST_MEMBER_GOVERNS);
        TG_STATUS_OK(fixture->governor->register_thermal_domain(rack));
        // The child has the smaller identity, so it is stored first.
        ThermalDomainDefinition child = group(1, {}, AggregationRule::HOTTEST_MEMBER_GOVERNS);
        child.parent = domain_id(5);
        TG_STATUS_OK(fixture->governor->register_thermal_domain(child));
        rack.generation = domain_generation(2);
        rack.children.push_back(domain_id(1));
        TG_STATUS_OK(fixture->governor->update_thermal_domain(rack));
        TG_STATUS_OK(fixture->governor->persist());
    }
    auto restarted = GovernorFixture::create_with_state(file.path);
    TG_CHECK(restarted != nullptr);
    TG_STATUS_OK(restarted->governor->load_durable());
    const auto snapshot = restarted->governor->snapshot();
    const auto* child = snapshot->find_domain(domain_id(1));
    const auto* rack = snapshot->find_domain(domain_id(5));
    TG_CHECK(child != nullptr && rack != nullptr);
    TG_CHECK(child->definition.parent.has_value());
    TG_CHECK_EQ(child->definition.parent->value(), 5U);
    TG_CHECK_EQ(rack->definition.children.size(), std::size_t{1});
}

TG_CASE(authority, an_update_is_held_to_the_rules_of_a_registration) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    ThermalDomainDefinition weighted =
        group(1, {device_subject(1)}, AggregationRule::CONFIGURED_WEIGHTED_RULE);
    weighted.generation = domain_generation(2);
    weighted.members.front().weight = 0.0;
    TG_STATUS_ERROR_CODE(fixture->governor->update_thermal_domain(weighted),
                         ThermalErrorCode::INVALID_ARGUMENT);
    ThermalDomainDefinition sensor =
        group(1, {device_subject(1)}, AggregationRule::NODE_SENSOR_GOVERNS);
    sensor.generation = domain_generation(2);
    TG_STATUS_ERROR_CODE(fixture->governor->update_thermal_domain(sensor),
                         ThermalErrorCode::INVALID_ARGUMENT);
}

TG_CASE(authority, a_state_that_cannot_be_read_back_is_not_saved) {
    const StateFile file("tg-authority-unreadable");
    {
        auto fixture = GovernorFixture::create_with_state(file.path);
        TG_CHECK(fixture != nullptr);
        prepare(tg_ctx, *fixture);
        TG_STATUS_OK(fixture->governor->persist());
        ThermalDomainDefinition definition =
            group(2, {}, AggregationRule::HOTTEST_MEMBER_GOVERNS);
        definition.evidence_source = std::string(70000, 'x');
        TG_STATUS_OK(fixture->governor->register_thermal_domain(definition));
        TG_CHECK(!fixture->governor->persist().ok());
    }
    auto restarted = GovernorFixture::create_with_state(file.path);
    TG_CHECK(restarted != nullptr);
    TG_STATUS_OK(restarted->governor->load_durable());
    TG_CHECK_EQ(restarted->governor->snapshot()->domains.size(), std::size_t{1});
}

TG_CASE(authority, a_save_waits_for_a_reader_of_the_file) {
    const StateFile target("tg-authority-reader");
    const StateFile scratch("tg-authority-scratch");
    TG_CHECK(tg::write_file(target.path, "old"));
    TG_CHECK(tg::write_file(scratch.path, "new"));
    std::ifstream reader(target.path, std::ios::binary);
    TG_CHECK(reader.good());
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    bool replaced = false;
    std::thread writer([&]() {
        started.store(true);
        replaced = DurableStore::atomic_replace(scratch.path, target.path).ok();
        finished.store(true);
    });
    while (!started.load()) {
        std::this_thread::yield();
    }
    // The replacement cannot succeed while the reader is there. Holding on for
    // a moment lets it meet the reader; the outcome does not depend on it.
    const auto held_since = std::chrono::steady_clock::now();
    while (!finished.load() &&
           std::chrono::steady_clock::now() - held_since < std::chrono::milliseconds{100}) {
        std::this_thread::yield();
    }
    reader.close();
    writer.join();
    TG_CHECK(replaced);
    std::string content;
    TG_CHECK(tg::read_file(target.path, content));
    TG_CHECK_EQ(content, std::string("new"));
}

TG_CASE(authority, a_save_is_not_replaced_by_an_older_one) {
    const StateFile file("tg-authority-order");
    auto fixture = GovernorFixture::create_with_state(file.path);
    TG_CHECK(fixture != nullptr);
    auto* governor = fixture->governor.get();
    // The older state is large and slow to encode, the newer one is small, so
    // a save that is not kept in order is overtaken.
    const auto describe = [governor](std::size_t length) {
        for (std::uint64_t i = 1; i <= 3; ++i) {
            DeviceRegistration device;
            device.device = DeviceId{StrongId<DeviceIdTag>{i}};
            device.generation = DeviceGeneration{StrongId<DeviceGenerationTag>{1}};
            device.provenance = Provenance::SYNTHETIC;
            for (std::size_t c = 0; c < kThermalCapabilityCount; ++c) {
                device.capabilities.set(static_cast<ThermalCapability>(c),
                                        CapabilityState::UNSUPPORTED, std::string(length, 'x'));
            }
            if (!governor->register_device(device).ok()) {
                return false;
            }
        }
        return true;
    };
    for (int round = 0; round < 4; ++round) {
        TG_CHECK(describe(60000));
        std::atomic<bool> finished{false};
        bool older_saved = false;
        std::thread older([governor, &finished, &older_saved]() {
            older_saved = governor->persist().ok();
            finished.store(true);
        });
        // A call that had to wait shows that the older state is being captured.
        // This only makes the overlap likely; the outcome is right without it.
        while (!finished.load()) {
            const auto before = std::chrono::steady_clock::now();
            (void)governor->epoch();
            if (std::chrono::steady_clock::now() - before > std::chrono::microseconds{200}) {
                break;
            }
        }
        const bool described = describe(1);
        const bool newer_saved = governor->persist().ok();
        older.join();
        TG_CHECK(described && newer_saved && older_saved);
        auto stored = DurableStore(file.path).load();
        TG_OK(stored);
        TG_CHECK_EQ(stored.value().state.devices.front().capabilities.detail(
                        ThermalCapability::TEMPERATURE).size(), std::size_t{1});
    }
}

// ---------------------------------------------------------------------------
// A restriction outlives the loss of its evidence
// ---------------------------------------------------------------------------

TG_CASE(authority, a_restarted_worker_does_not_lift_a_restriction) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_STATUS_OK(fixture->governor->register_worker(worker_id(1), boot_id(1), Label{"a"}));
    TG_OK(fixture->publish(1, 85.0, 1, 1, 1, worker_id(1), boot_id(1)));
    TG_STATUS_OK(fixture->governor->note_worker_death(worker_id(1), boot_id(1), "killed"));
    TG_CHECK_EQ(evaluate(*fixture).state, ThermalState::REVALIDATION_REQUIRED);
    TG_STATUS_OK(fixture->governor->register_worker(worker_id(1), boot_id(2), Label{"a"}));
    TG_OK(fixture->publish(1, 60.0, 1, 1, 1, worker_id(1), boot_id(2)));
    TG_CHECK_EQ(evaluate(*fixture).state, ThermalState::DERATED);
    TG_PHASE("the new incarnation proves the recovery");
    for (int sample = 0; sample < 2; ++sample) {
        fixture->advance(1000);
        TG_OK(fixture->publish(1, 60.0, 1, 1, 1, worker_id(1), boot_id(2)));
    }
    TG_CHECK_EQ(evaluate(*fixture).state, ThermalState::NORMAL);
}

TG_CASE(authority, a_gap_in_the_telemetry_does_not_lift_a_restriction) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_OK(fixture->publish(1, 95.0));
    fixture->advance(5000);
    TG_CHECK_EQ(evaluate(*fixture).state, ThermalState::REVALIDATION_REQUIRED);
    TG_OK(fixture->publish(1, 60.0));
    const ThermalEvaluation evaluation = evaluate(*fixture);
    TG_CHECK_EQ(evaluation.state, ThermalState::DERATED);
    TG_CHECK_EQ(evaluation.derating, DeratingLevel::NO_SAFE_EXECUTION);
}

TG_CASE(authority, a_coordinator_restart_does_not_lift_a_restriction) {
    const StateFile file("tg-authority-restricted");
    {
        auto fixture = GovernorFixture::create_with_state(file.path);
        TG_CHECK(fixture != nullptr);
        prepare(tg_ctx, *fixture);
        TG_OK(fixture->publish(1, 85.0));
        TG_STATUS_OK(fixture->governor->persist());
    }
    auto restarted = GovernorFixture::create_with_state(file.path);
    TG_CHECK(restarted != nullptr);
    TG_STATUS_OK(restarted->governor->load_durable());
    TG_OK(restarted->publish(1, 60.0));
    TG_CHECK_EQ(evaluate(*restarted).state, ThermalState::DERATED);
    TG_OK(restarted->publish_after(1000, 1, 60.0));
    TG_OK(restarted->publish_after(1000, 1, 60.0));
    TG_CHECK_EQ(evaluate(*restarted).state, ThermalState::NORMAL);
}

TG_CASE(authority, leaving_the_critical_band_permits_nothing_yet) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_OK(fixture->publish(1, 95.0));
    TG_OK(fixture->publish(1, 85.0));
    const ThermalEvaluation evaluation = evaluate(*fixture);
    TG_CHECK_EQ(evaluation.derating, DeratingLevel::NO_SAFE_EXECUTION);
    TG_CHECK_EQ(evaluation.decision, ThermalDecision::DENY);
    TG_CHECK_EQ(evaluation.permitted_concurrency.value(), 0.0);
    ThermalAdmissionRequest request;
    request.domain = domain_id(1);
    request.workload = WorkloadId{StrongId<WorkloadIdTag>{1}};
    request.profile = WorkloadThermalProfile::LOW_THERMAL_INTENSITY;
    auto admission = fixture->governor->evaluate_admission(request);
    TG_OK(admission);
    TG_CHECK_EQ(admission.value().decision, AdmissionDecision::DENY);
}

TG_CASE(authority, a_first_hot_reading_reports_its_derating) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_OK(fixture->publish(1, 85.0));
    TG_CHECK_EQ(evaluate(*fixture).derating, DeratingLevel::DERATED_COMBINED);
}

TG_CASE(authority, an_operator_authorises_one_recovery) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    ThermalPolicy policy = next_policy(*fixture);
    policy.recovery.require_explicit_authorization = true;
    TG_OK(fixture->governor->set_policy(policy));
    const auto cool_down = [&fixture]() {
        bool published = true;
        for (int sample = 0; sample < 3; ++sample) {
            published = fixture->publish_after(1000, 1, 60.0).has_value() && published;
        }
        return published;
    };
    TG_OK(fixture->publish(1, 85.0));
    TG_CHECK(cool_down());
    TG_CHECK_EQ(evaluate(*fixture).state, ThermalState::DERATED);
    TG_STATUS_OK(fixture->governor->authorize_recovery(domain_id(1), "inspected"));
    TG_CHECK_EQ(evaluate(*fixture).state, ThermalState::NORMAL);
    TG_PHASE("a second incident");
    TG_OK(fixture->publish(1, 85.0));
    TG_CHECK(cool_down());
    TG_CHECK_EQ(evaluate(*fixture).state, ThermalState::DERATED);
}

TG_CASE(authority, a_query_answers_for_the_present) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_OK(fixture->publish(1, 60.0));
    fixture->advance(5000);
    auto envelope = fixture->governor->query_envelope(domain_id(1));
    TG_OK(envelope);
    TG_CHECK_EQ(envelope.value().decision, ThermalDecision::REVALIDATION_REQUIRED);
    auto state = fixture->governor->query_state(domain_id(1));
    TG_OK(state);
    TG_CHECK_EQ(state.value(), ThermalState::REVALIDATION_REQUIRED);
}

// ---------------------------------------------------------------------------
// Devices, workers and evidence
// ---------------------------------------------------------------------------

TG_CASE(authority, a_new_device_generation_ends_the_old_evidence) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_OK(fixture->publish(1, 50.0));
    TG_CHECK_EQ(evaluate(*fixture).state, ThermalState::NORMAL);
    TG_STATUS_OK(fixture->add_device(1, 2));
    TG_CHECK_EQ(evaluate(*fixture).state, ThermalState::REVALIDATION_REQUIRED);
}

TG_CASE(authority, a_retired_incarnation_does_not_return) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_STATUS_OK(fixture->governor->register_worker(worker_id(1), boot_id(1), Label{"a"}));
    TG_STATUS_OK(fixture->governor->note_worker_death(worker_id(1), boot_id(1), "killed"));
    TG_STATUS_ERROR_CODE(fixture->governor->worker_heartbeat(worker_id(1), boot_id(1)),
                         ThermalErrorCode::STALE_WORKER);
    TG_STATUS_ERROR_CODE(
        fixture->governor->register_worker(worker_id(1), boot_id(1), Label{"a"}),
        ThermalErrorCode::STALE_WORKER);
    TG_ERROR_CODE(fixture->publish(1, 40.0, 1, 1, 1, worker_id(1), boot_id(1)),
                  ThermalErrorCode::STALE_WORKER);
}

TG_CASE(authority, a_full_registry_still_admits_new_generations) {
    GovernorConfig config;
    config.max_devices = 1;
    config.max_workers = 1;
    auto fixture = create_with(std::move(config));
    TG_CHECK(fixture != nullptr);
    TG_STATUS_OK(fixture->add_device(1, 1));
    TG_STATUS_OK(fixture->add_device(1, 2));
    TG_STATUS_ERROR_CODE(fixture->add_device(2), ThermalErrorCode::RESOURCE_EXHAUSTED);
    TG_STATUS_OK(fixture->governor->register_worker(worker_id(1), boot_id(1), Label{"a"}));
    TG_STATUS_OK(fixture->governor->register_worker(worker_id(1), boot_id(2), Label{"a"}));
    TG_STATUS_ERROR_CODE(
        fixture->governor->register_worker(worker_id(2), boot_id(1), Label{"b"}),
        ThermalErrorCode::RESOURCE_EXHAUSTED);
}

TG_CASE(authority, a_worker_death_leaves_the_other_workers_alone) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture, 2);
    for (std::uint64_t i = 1; i <= 2; ++i) {
        TG_STATUS_OK(fixture->governor->register_worker(worker_id(i), boot_id(i), Label{"w"}));
    }
    TG_OK(fixture->publish(1, 60.0, 1, 1, 1, worker_id(1), boot_id(1)));
    TG_OK(fixture->publish(2, 85.0, 2, 1, 1, worker_id(2), boot_id(2)));
    auto action = authorize(*fixture, MitigationIntent::REQUEST_CLOCK_REDUCTION, 2);
    TG_OK(action);
    TG_OK(fixture->governor->record_action_dispatch(action.value()));
    for (int sample = 0; sample < 2; ++sample) {
        fixture->advance(1000);
        TG_OK(fixture->publish(2, 60.0, 2, 1, 1, worker_id(2), boot_id(2)));
    }
    TG_STATUS_OK(fixture->governor->note_worker_death(worker_id(1), boot_id(1), "killed"));
    TG_PHASE("the samples of the living worker still count");
    fixture->advance(1000);
    ThermalEvidence fresh = observation(*fixture, 2, 60.0, 2);
    fresh.worker = worker_id(2);
    fresh.worker_boot = boot_id(2);
    auto verification = fixture->governor->verify_action(action.value(), fresh);
    TG_CHECK_EQ(evaluate(*fixture, 2).state, ThermalState::NORMAL);
    TG_PHASE("its action can still be verified");
    TG_OK(verification);
    TG_CHECK_EQ(verification.value().resulting_lifecycle, ActionLifecycle::EFFECTIVE);
}

TG_CASE(authority, a_measurement_from_the_future_is_refused) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    ThermalEvidence ahead = observation(*fixture, 1, 50.0);
    ahead.measured_at = fixture->clock->now() + std::chrono::hours{1};
    TG_ERROR_CODE(fixture->governor->publish_temperature(ahead),
                  ThermalErrorCode::INVALID_ARGUMENT);
    TG_PHASE("the age of the oldest representable time does not wrap");
    fixture->advance(1000);
    ThermalEvidence ancient = observation(*fixture, 1, 50.0);
    ancient.measured_at = SteadyTimePoint::min();
    TG_OK(fixture->governor->publish_temperature(ancient));
    TG_CHECK_EQ(evaluate(*fixture).state, ThermalState::REVALIDATION_REQUIRED);
}

TG_CASE(authority, an_older_measurement_of_another_worker_is_stale) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    for (std::uint64_t i = 1; i <= 2; ++i) {
        TG_STATUS_OK(fixture->governor->register_worker(worker_id(i), boot_id(i), Label{"w"}));
    }
    ThermalEvidence late = observation(*fixture, 1, 50.0);
    late.worker = worker_id(2);
    late.worker_boot = boot_id(2);
    fixture->advance(500);
    TG_OK(fixture->publish(1, 87.0, 1, 1, 1, worker_id(1), boot_id(1)));
    TG_ERROR_CODE(fixture->governor->publish_temperature(late),
                  ThermalErrorCode::STALE_TELEMETRY);
    TG_CHECK_EQ(evaluate(*fixture).headroom.current_temperature.value(), 87.0);
}

TG_CASE(authority, a_throttle_class_agrees_with_its_reasons) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    ThermalEvidence denied = observation(*fixture, 1, 50.0);
    denied.throttle = ThrottleObservation::from_raw(bits(ThrottleReasonBit::HW_THERMAL_SLOWDOWN));
    denied.throttle->classification = ThrottleClass::NO_THROTTLE_OBSERVED;
    TG_ERROR_CODE(fixture->governor->publish_temperature(denied),
                  ThermalErrorCode::INVALID_ARGUMENT);
    ThermalEvidence invented = observation(*fixture, 1, 50.0);
    invented.throttle = ThrottleObservation{};
    invented.throttle->classification = ThrottleClass::THERMAL_THROTTLE_OBSERVED;
    TG_ERROR_CODE(fixture->governor->publish_temperature(invented),
                  ThermalErrorCode::INVALID_ARGUMENT);
}

TG_CASE(authority, a_policy_margin_is_finite) {
    const double infinite = std::numeric_limits<double>::infinity();
    const double undefined = std::numeric_limits<double>::quiet_NaN();
    for (const double value : {infinite, undefined}) {
        ThermalPolicy recovery = ThermalPolicy::make_default();
        recovery.margins.recovery_margin = TemperatureDelta{value};
        TG_CHECK(!validate_policy(recovery).ok());
        ThermalPolicy safety = ThermalPolicy::make_default();
        safety.margins.policy_safety_margin = TemperatureDelta{value};
        TG_CHECK(!validate_policy(safety).ok());
        ThermalPolicy demand = ThermalPolicy::make_default();
        demand.workload_restrictions.front().extra_headroom_demand = TemperatureDelta{value};
        TG_CHECK(!validate_policy(demand).ok());
    }
}

TG_CASE(authority, a_snapshot_shows_the_evidence_of_a_domain) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_OK(fixture->publish(1, 61.0));
    const auto snapshot = fixture->governor->snapshot();
    const auto* domain = snapshot->find_domain(domain_id(1));
    TG_CHECK(domain != nullptr && domain->evidence.has_value());
    TG_CHECK_EQ(domain->evidence->temperature.value(), 61.0);
    TG_CHECK_EQ(domain->freshness, FreshnessState::FRESH);
    const auto* device = snapshot->find_device(DeviceId{StrongId<DeviceIdTag>{1}});
    TG_CHECK(device != nullptr);
    TG_CHECK_EQ(device->freshness, FreshnessState::FRESH);
}

// ---------------------------------------------------------------------------
// Aggregation
// ---------------------------------------------------------------------------

TG_CASE(authority, a_silent_member_is_not_hidden_by_the_others) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture, 2);
    TG_STATUS_OK(fixture->governor->register_thermal_domain(group(
        9, {device_subject(1), device_subject(2)}, AggregationRule::HOTTEST_MEMBER_GOVERNS)));
    TG_OK(fixture->publish(1, 50.0, 1));
    TG_CHECK_EQ(evaluate(*fixture, 9).state, ThermalState::REVALIDATION_REQUIRED);
    TG_OK(fixture->publish(2, 51.0, 2));
    TG_CHECK_EQ(evaluate(*fixture, 9).state, ThermalState::NORMAL);
    TG_PHASE("the second member falls silent");
    TG_OK(fixture->publish_after(800, 1, 50.0));
    TG_OK(fixture->publish_after(800, 1, 50.0));
    TG_CHECK_EQ(evaluate(*fixture, 9).state, ThermalState::REVALIDATION_REQUIRED);
}

TG_CASE(authority, a_device_does_not_stand_in_for_the_node_sensor) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    const SubjectRef node = SubjectRef::for_node(NodeId{StrongId<NodeIdTag>{1}},
                                                 NodeGeneration{StrongId<NodeGenerationTag>{1}});
    TG_STATUS_OK(fixture->governor->register_thermal_domain(
        group(9, {device_subject(1), node}, AggregationRule::NODE_SENSOR_GOVERNS)));
    TG_OK(fixture->publish(1, 50.0));
    TG_CHECK(evaluate(*fixture, 9).decision != ThermalDecision::ALLOW);
    ThermalEvidence sensor = observation(*fixture, 1, 55.0, 9);
    sensor.subject = node;
    TG_OK(fixture->governor->publish_node_temperature(sensor));
    TG_CHECK_EQ(evaluate(*fixture, 9).state, ThermalState::NORMAL);
    TG_CHECK_EQ(evaluate(*fixture, 9).headroom.current_temperature.value(), 55.0);
}

TG_CASE(authority, a_cool_member_does_not_witness_for_a_hot_one) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture, 2);
    ThermalPolicy policy = next_policy(*fixture);
    policy.freshness.min_evidence_span = Milliseconds{0};
    TG_OK(fixture->governor->set_policy(policy));
    TG_STATUS_OK(fixture->governor->register_thermal_domain(group(
        9, {device_subject(1), device_subject(2)}, AggregationRule::HOTTEST_MEMBER_GOVERNS)));
    TG_OK(fixture->publish(1, 85.0, 1));
    for (int sample = 0; sample < 4; ++sample) {
        TG_OK(fixture->publish(2, 50.0, 2));
    }
    TG_CHECK_EQ(evaluate(*fixture, 9).state, ThermalState::DERATED);
    TG_OK(fixture->publish(1, 60.0, 1));
    TG_CHECK_EQ(evaluate(*fixture, 9).state, ThermalState::DERATED);
}

TG_CASE(authority, a_foreign_device_does_not_witness_for_a_domain) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture, 2);
    TG_OK(fixture->publish(1, 85.0, 1));
    // Device 2 is no member of domain 1 but names it.
    for (int sample = 0; sample < 3; ++sample) {
        TG_OK(fixture->publish_after(1000, 2, 50.0, 1));
    }
    TG_OK(fixture->publish(1, 60.0, 1));
    TG_CHECK_EQ(evaluate(*fixture, 1).state, ThermalState::DERATED);
}

TG_CASE(authority, a_group_served_by_two_workers_can_recover) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture, 2);
    TG_STATUS_OK(fixture->governor->register_worker(worker_id(1), boot_id(3), Label{"a"}));
    TG_STATUS_OK(fixture->governor->register_worker(worker_id(2), boot_id(7), Label{"b"}));
    TG_STATUS_OK(fixture->governor->register_thermal_domain(group(
        9, {device_subject(1), device_subject(2)}, AggregationRule::HOTTEST_MEMBER_GOVERNS)));
    const auto round = [&fixture](double first, double second) {
        return fixture->publish(1, first, 1, 1, 1, worker_id(1), boot_id(3)).has_value() &&
               fixture->publish(2, second, 2, 1, 1, worker_id(2), boot_id(7)).has_value();
    };
    TG_CHECK(round(85.0, 84.0));
    TG_CHECK_EQ(evaluate(*fixture, 9).state, ThermalState::DERATED);
    for (int sample = 0; sample < 4; ++sample) {
        fixture->advance(1000);
        TG_CHECK(round(60.0, 61.0));
    }
    TG_CHECK_EQ(evaluate(*fixture, 9).state, ThermalState::NORMAL);
}

TG_CASE(authority, a_throttling_member_is_not_hidden_by_a_hotter_one) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    for (std::uint64_t i = 1; i <= 2; ++i) {
        TG_STATUS_OK(fixture->add_device(i, 1, CapabilityState::SUPPORTED_SYNTHETIC,
                                         CapabilityState::SUPPORTED_SYNTHETIC));
        TG_STATUS_OK(fixture->add_accelerator_domain(i, 1, i));
    }
    TG_STATUS_OK(fixture->governor->register_thermal_domain(group(
        9, {device_subject(1), device_subject(2)}, AggregationRule::HOTTEST_MEMBER_GOVERNS)));
    TG_OK(fixture->publish(1, 70.0, 1, 1, 1, WorkerId{}, WorkerBootId{},
                           ThrottleObservation::from_raw(0)));
    TG_OK(fixture->publish(
        2, 60.0, 2, 1, 1, WorkerId{}, WorkerBootId{},
        ThrottleObservation::from_raw(bits(ThrottleReasonBit::HW_THERMAL_SLOWDOWN))));
    TG_CHECK_EQ(evaluate(*fixture, 9).state, ThermalState::THROTTLING);
}

// ---------------------------------------------------------------------------
// Coupling
// ---------------------------------------------------------------------------

TG_CASE(authority, mutually_coupled_domains_recover) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture, 2);
    TG_STATUS_OK(fixture->governor->register_coupling(edge(1, 1, 2)));
    TG_STATUS_OK(fixture->governor->register_coupling(edge(2, 2, 1)));
    TG_OK(fixture->publish(2, 60.0, 2));
    TG_OK(fixture->publish(1, 85.0, 1));
    TG_CHECK_EQ(evaluate(*fixture, 2).state, ThermalState::DERATED);
    for (int sample = 0; sample < 5; ++sample) {
        fixture->advance(1000);
        TG_OK(fixture->publish(1, 60.0, 1));
        TG_OK(fixture->publish(2, 60.0, 2));
    }
    TG_CHECK_EQ(evaluate(*fixture, 1).state, ThermalState::NORMAL);
    TG_CHECK_EQ(evaluate(*fixture, 2).state, ThermalState::NORMAL);
}

TG_CASE(authority, pressure_stops_at_the_propagation_depth) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture, 4);
    for (std::uint64_t i = 1; i <= 3; ++i) {
        TG_STATUS_OK(fixture->governor->register_coupling(edge(i, i, i + 1)));
        TG_OK(fixture->publish(i + 1, 50.0, i + 1));
    }
    TG_OK(fixture->publish(1, 85.0, 1));
    // The default policy lets pressure travel two edges.
    TG_CHECK_EQ(evaluate(*fixture, 2).state, ThermalState::DERATED);
    TG_CHECK_EQ(evaluate(*fixture, 3).state, ThermalState::DERATED);
    TG_CHECK_EQ(evaluate(*fixture, 4).state, ThermalState::NORMAL);
}

TG_CASE(authority, an_undirected_coupling_presses_both_ways) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture, 2);
    CouplingRelation relation = edge(1, 1, 2);
    relation.directed = false;
    TG_STATUS_OK(fixture->governor->register_coupling(relation));
    TG_OK(fixture->publish(1, 50.0, 1));
    TG_OK(fixture->publish(2, 85.0, 2));
    TG_CHECK_EQ(evaluate(*fixture, 1).state, ThermalState::DERATED);
}

TG_CASE(authority, a_policy_may_waive_the_recovery_of_coupled_domains) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture, 2);
    ThermalPolicy policy = next_policy(*fixture);
    policy.coupling.co_derate_coupled_domains = false;
    policy.recovery.require_coupled_domains_recovered = false;
    TG_OK(fixture->governor->set_policy(policy));
    TG_STATUS_OK(fixture->governor->register_coupling(edge(1, 1, 2)));
    TG_OK(fixture->publish(1, 85.0, 1));
    TG_OK(fixture->publish(2, 85.0, 2));
    for (int sample = 0; sample < 3; ++sample) {
        fixture->advance(1000);
        TG_OK(fixture->publish(1, 85.0, 1));
        TG_OK(fixture->publish(2, 60.0, 2));
    }
    TG_CHECK_EQ(evaluate(*fixture, 2).state, ThermalState::NORMAL);
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

TG_CASE(authority, a_second_policy_does_not_supersede_the_actions_of_the_first) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    ThermalPolicy other = ThermalPolicy::make_default();
    other.id = ThermalPolicyId{StrongId<ThermalPolicyIdTag>{2}};
    TG_OK(fixture->governor->set_policy(other));
    TG_OK(fixture->publish(1, 85.0));
    auto action = authorize(*fixture, MitigationIntent::REQUEST_CLOCK_REDUCTION);
    TG_OK(action);
    TG_OK(fixture->governor->record_action_dispatch(action.value()));
    fixture->advance(500);
    auto verification =
        fixture->governor->verify_action(action.value(), observation(*fixture, 1, 81.0));
    TG_OK(verification);
    TG_CHECK_EQ(verification.value().resulting_lifecycle, ActionLifecycle::PARTIALLY_EFFECTIVE);
}

TG_CASE(authority, a_prohibited_intent_is_not_authorised) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_OK(fixture->publish(1, 85.0));
    TG_ERROR_CODE(authorize(*fixture, MitigationIntent::REQUEST_CLOCK_RESTORE),
                  ThermalErrorCode::ACTION_INFEASIBLE);
    TG_ERROR_CODE(authorize(*fixture, MitigationIntent::REQUEST_CONTAINMENT),
                  ThermalErrorCode::ACTION_INFEASIBLE);
    fixture->advance(5000);
    TG_ERROR_CODE(authorize(*fixture, MitigationIntent::REQUEST_CONCURRENCY_RESTORE),
                  ThermalErrorCode::ACTION_INFEASIBLE);
}

TG_CASE(authority, a_restoration_is_not_dispatched_into_heat) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_OK(fixture->publish(1, 50.0));
    auto action = authorize(*fixture, MitigationIntent::REQUEST_CLOCK_RESTORE);
    TG_OK(action);
    TG_OK(fixture->publish(1, 95.0));
    TG_ERROR_CODE(fixture->governor->record_action_dispatch(action.value()),
                  ThermalErrorCode::ACTION_INFEASIBLE);
    TG_CHECK_EQ(fixture->governor->get_action(action.value()).value().lifecycle,
                ActionLifecycle::SUPERSEDED);
}

TG_CASE(authority, a_settled_action_keeps_its_outcome) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_OK(fixture->publish(1, 85.0));
    auto action = authorize(*fixture, MitigationIntent::REQUEST_CLOCK_REDUCTION);
    TG_OK(action);
    TG_OK(fixture->governor->record_action_dispatch(action.value()));
    ActionResult failure =
        result_for(fixture->governor->get_action(action.value()).value(), false);
    failure.detail = "backend failed";
    TG_OK(fixture->governor->record_action_result(failure));
    TG_OK(fixture->governor->set_policy(next_policy(*fixture)));
    TG_ERROR_CODE(fixture->governor->record_action_result(failure),
                  ThermalErrorCode::ACTION_SUPERSEDED);
    TG_OK(fixture->governor->cancel_action(action.value(), "too late"));
    const ThermalAction settled = fixture->governor->get_action(action.value()).value();
    TG_CHECK_EQ(settled.lifecycle, ActionLifecycle::FAILED);
    TG_CHECK_EQ(settled.detail, std::string("backend failed"));
}

TG_CASE(authority, a_repeated_acknowledgement_is_judged_by_its_answer) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_OK(fixture->publish(1, 85.0));
    auto action = authorize(*fixture, MitigationIntent::REQUEST_CLOCK_REDUCTION);
    TG_OK(action);
    TG_OK(fixture->governor->record_action_dispatch(action.value()));
    const ThermalAction dispatched = fixture->governor->get_action(action.value()).value();
    ActionAck ack;
    ack.action_id = dispatched.id;
    ack.action_generation = dispatched.generation;
    ack.coordinator_epoch = fixture->governor->epoch();
    ack.device_generation = dispatched.authority.device_generation;
    ack.domain_generation = dispatched.authority.domain_generation;
    ack.accepted = true;
    ack.detail = "applied after one rejected attempt";
    TG_OK(fixture->governor->record_action_ack(ack));
    TG_OK(fixture->governor->record_action_ack(ack));
    ack.accepted = false;
    TG_ERROR_CODE(fixture->governor->record_action_ack(ack),
                  ThermalErrorCode::DUPLICATE_CONFLICT);
}

TG_CASE(authority, settled_records_make_room_for_new_ones) {
    GovernorConfig config;
    config.max_actions = 2;
    config.max_verifications = 1;
    auto fixture = create_with(std::move(config));
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_OK(fixture->publish(1, 85.0));
    for (int round = 0; round < 4; ++round) {
        auto action = authorize(*fixture, MitigationIntent::REQUEST_CLOCK_REDUCTION);
        TG_OK(action);
        TG_OK(fixture->governor->record_action_dispatch(action.value()));
        fixture->advance(100);
        TG_OK(fixture->governor->verify_action(action.value(), observation(*fixture, 1, 85.0)));
    }
    TG_CHECK_EQ(fixture->governor->verifications().size(), std::size_t{1});
    TG_PHASE("an unsettled action is never dropped");
    TG_OK(authorize(*fixture, MitigationIntent::REQUEST_CLOCK_REDUCTION));
    TG_OK(authorize(*fixture, MitigationIntent::REQUEST_CLOCK_REDUCTION));
    TG_ERROR_CODE(authorize(*fixture, MitigationIntent::REQUEST_CLOCK_REDUCTION),
                  ThermalErrorCode::RESOURCE_EXHAUSTED);
}

TG_CASE(authority, a_verification_rests_on_evidence_of_its_domain) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture, 2);
    TG_OK(fixture->publish(1, 85.0, 1));
    auto action = authorize(*fixture, MitigationIntent::REQUEST_CLOCK_REDUCTION);
    TG_OK(action);
    TG_OK(fixture->publish(1, 81.0, 1));
    TG_OK(fixture->governor->record_action_dispatch(action.value()));
    fixture->advance(100);
    TG_PHASE("another device says nothing about this domain");
    TG_ERROR_CODE(
        fixture->governor->verify_action(action.value(), observation(*fixture, 2, 40.0, 2)),
        ThermalErrorCode::EVIDENCE_STALE);
    TG_PHASE("a reading that has aged out proves nothing");
    ThermalEvidence aged = observation(*fixture, 1, 60.0, 1);
    fixture->advance(5000);
    TG_ERROR_CODE(fixture->governor->verify_action(action.value(), aged),
                  ThermalErrorCode::EVIDENCE_STALE);
    TG_CHECK_EQ(fixture->governor->get_action(action.value()).value().lifecycle,
                ActionLifecycle::DISPATCHED);
}

TG_CASE(authority, a_verification_applies_the_epsilon_of_the_policy) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    ThermalPolicy policy = next_policy(*fixture);
    policy.verification.improvement_epsilon = TemperatureDelta{5.0};
    TG_OK(fixture->governor->set_policy(policy));
    TG_OK(fixture->publish(1, 85.0));
    auto action = authorize(*fixture, MitigationIntent::REQUEST_CLOCK_REDUCTION);
    TG_OK(action);
    TG_OK(fixture->governor->record_action_dispatch(action.value()));
    fixture->advance(100);
    auto verification =
        fixture->governor->verify_action(action.value(), observation(*fixture, 1, 83.0));
    TG_OK(verification);
    TG_CHECK_EQ(verification.value().resulting_lifecycle, ActionLifecycle::INEFFECTIVE);
}

TG_CASE(authority, nothing_is_authorised_after_a_shutdown) {
    auto fixture = GovernorFixture::create();
    TG_CHECK(fixture != nullptr);
    prepare(tg_ctx, *fixture);
    TG_OK(fixture->publish(1, 85.0));
    TG_STATUS_OK(fixture->governor->shutdown());
    TG_ERROR_CODE(authorize(*fixture, MitigationIntent::REQUEST_CLOCK_REDUCTION),
                  ThermalErrorCode::REVALIDATION_REQUIRED);
}

TG_CASE(authority, a_shutdown_that_did_not_save_is_not_repeated_as_a_success) {
    const std::string directory = tg::unique_temp_directory("tg-authority-gone");
    auto fixture = GovernorFixture::create_with_state(directory + "/state");
    TG_CHECK(fixture != nullptr);
    tg::remove_directory(directory);
    TG_CHECK(!fixture->governor->shutdown().ok());
    TG_CHECK(!fixture->governor->shutdown().ok());
}
