/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "appstore_request_coordinator.hpp"

#include <utility>

namespace appstore_ui {

AppStoreRequestCoordinator::AppStoreRequestCoordinator(
    AppStoreSessionState &session, AppStoreTaskService &tasks,
    CatalogController &catalog, DetailActionController &detail,
    Dependencies dependencies)
    : session_(session), tasks_(tasks), catalog_(catalog), detail_(detail),
      dependencies_(std::move(dependencies))
{
}

void AppStoreRequestCoordinator::log(const std::string &message) const
{
    if (dependencies_.log) dependencies_.log(message);
}

void AppStoreRequestCoordinator::request_summary(SummaryPurpose purpose)
{
    if (dependencies_.exit_requested && dependencies_.exit_requested()) return;
    const appstore::SortRule rule = session_.catalog.sort_rule();
    const TaskStartResult started = tasks_.request_summary(rule, dependencies_.load_summary,
                                                           purpose);
    if (started == TaskStartResult::Deferred) {
        log("summary refresh deferred: already running");
        return;
    }
    if (started == TaskStartResult::Failed) {
        session_.status.value() = "Unable to refresh app list";
        if (purpose == SummaryPurpose::StartupCatalog) {
            session_.sync.startup_active = false;
            if (session_.screen == Screen::StartupSync) session_.screen = Screen::Home;
        }
        log("summary refresh failed: worker start");
        return;
    }
    log("summary refresh started rule=" + std::to_string(static_cast<int>(rule)));
}

void AppStoreRequestCoordinator::request_package_status()
{
    if (dependencies_.exit_requested && dependencies_.exit_requested()) return;
    const TaskStartResult started =
        tasks_.request_package_status(dependencies_.load_package_status);
    if (started == TaskStartResult::Deferred) {
        log("package status refresh deferred: already running");
        return;
    }
    if (started == TaskStartResult::Failed) {
        log("package status refresh failed: worker start");
        return;
    }
}

bool AppStoreRequestCoordinator::poll_package_status()
{
    PackageStatusRequest request;
    appstore::SummaryData summary;
    if (!tasks_.take_package_status(request, summary)) return false;
    bool changed = false;
    if (summary.package_status_valid) {
        package_status_failures_ = 0;
        const bool was_running = session_.package_running;
        session_.package_running = summary.package_running;
        const std::string warning = "Package installation still running";
        if (summary.package_running) {
            if (session_.status.value() != warning) {
                session_.status.value() = warning;
                changed = true;
            }
        } else if (session_.status.value() == warning) {
            session_.status.value().clear();
            changed = true;
        }
        if (was_running != summary.package_running) changed = true;
        if (was_running && !summary.package_running) request_summary();
    } else if (++package_status_failures_ >= 5) {
        log("package status polling stopped after repeated failures");
        package_status_failures_ = 0;
        if (session_.package_running) {
            session_.package_running = false;
            changed = true;
        }
        if (session_.status.value() == "Package installation still running") {
            session_.status.value().clear();
            changed = true;
        }
    }
    return changed;
}

bool AppStoreRequestCoordinator::poll_summary()
{
    SummaryRequest request;
    appstore::SummaryData summary;
    std::optional<SummaryRequest> deferred;
    if (!tasks_.take_summary(request, summary, &deferred)) return false;
    log("summary refresh completed apps=" + std::to_string(summary.apps.size()) +
        " categories=" + std::to_string(summary.categories.size()));
    catalog_.apply_summary(summary);
    if (!session_.package_running) package_status_failures_ = 0;
    if (request.purpose == SummaryPurpose::StartupCatalog) {
        session_.sync.startup_active = false;
        if (session_.screen == Screen::StartupSync) session_.screen = Screen::Home;
    }
    if (deferred) request_summary(deferred->purpose);
    return true;
}

void AppStoreRequestCoordinator::start_plan(const std::string &action,
                                            const std::string &app_id)
{
    if (dependencies_.exit_requested && dependencies_.exit_requested()) return;
    const TaskStartResult started = tasks_.start_plan(action, app_id, session_.screen);
    if (started == TaskStartResult::Busy) {
        session_.status.value() = "Plan check already running";
        return;
    }
    session_.status.value() = "Checking install plan...";
    if (started == TaskStartResult::Failed)
        session_.status.value() = "Unable to check install plan";
}

bool AppStoreRequestCoordinator::poll_plan()
{
    PlanRequest request;
    PlanResult result;
    if (!tasks_.take_plan(request, result)) return false;
    detail_.apply_plan_result(request.action, request.app_id, request.origin_screen,
                              result.rc, result.output);
    return true;
}

} // namespace appstore_ui
