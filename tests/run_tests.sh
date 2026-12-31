#!/bin/sh
# SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
# SPDX-License-Identifier: MIT

set -eu
export M5APPSTORE_INSTALL_REPORT_URL=
unset M5APPSTORE_INSTALL_REPORT_CA_BUNDLE
unset M5APPSTORE_INSTALL_REPORT_TIMEOUT
unset M5APPSTORE_INSTALL_REPORT_SERIAL_FILE
unset M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL
build_dir="${TMPDIR:-/tmp}/appstore-tests"
ext_components_path="${CARDPUTERZERO_EXT_COMPONENTS_PATH:-$(dirname "$0")/../../../ext_components}"
mkdir -p "$build_dir"
"$(dirname "$0")/test_backend_boundaries.sh"
python3 "$(dirname "$0")/test_package_status_contract.py"
python3 "$(dirname "$0")/test_lodepng_override_contract.py"
lodepng_sdk="${CARDPUTERZERO_SDK_PATH:-$ext_components_path/../SDK}"
lodepng_src="$(dirname "$0")/../main/lvgl/lodepng.c"
if [ ! -f "$lodepng_src" ]; then
    lodepng_src="$lodepng_sdk/github_source/lvgl/lvgl_9_5/lvgl/src/libs/lodepng/lodepng.c"
fi
${CXX:-g++} -x c -std=c11 \
    -DLV_CONF_SKIP -DLV_USE_LODEPNG=1 -DLODEPNG_NO_COMPILE_DISK -DLODEPNG_NO_COMPILE_ENCODER -Wno-unused-function \
    -I"$lodepng_sdk/github_source/lvgl/lvgl_9_5/lvgl/src/libs/lodepng" \
    -I"$lodepng_sdk/github_source/lvgl/lvgl_9_5/lvgl/src" \
    -c "$(dirname "$0")/test_lodepng_16bit.c" -o "$build_dir/test_lodepng_16bit.o"
${CXX:-g++} -x c -std=c11 \
    -DLV_CONF_SKIP -DLV_USE_LODEPNG=1 -DLODEPNG_NO_COMPILE_DISK -DLODEPNG_NO_COMPILE_ENCODER -Wno-unused-function \
    -I"$lodepng_sdk/github_source/lvgl/lvgl_9_5/lvgl/src/libs/lodepng" \
    -I"$lodepng_sdk/github_source/lvgl/lvgl_9_5/lvgl/src" \
    -c "$lodepng_src" -o "$build_dir/lodepng_override.o"
${CXX:-g++} "$build_dir/test_lodepng_16bit.o" "$build_dir/lodepng_override.o" -o "$build_dir/test_lodepng_16bit"
"$build_dir/test_lodepng_16bit"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/include" -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_appstore_paths.cpp" \
    "$(dirname "$0")/../main/ui/appstore_paths.cpp" \
    -o "$build_dir/test_appstore_paths"
"$build_dir/test_appstore_paths"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_catalog_state.cpp" \
    "$(dirname "$0")/../main/ui/catalog_state.cpp" \
    -o "$build_dir/test_catalog_state"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/interface" \
    "$(dirname "$0")/test_package_status.cpp" \
    "$(dirname "$0")/../main/interface/appstore_protocol.cpp" \
    -o "$build_dir/test_package_status"
"$build_dir/test_package_status"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_horizontal_marquee.cpp" \
    -o "$build_dir/test_horizontal_marquee"
"$build_dir/test_horizontal_marquee"
"$build_dir/test_catalog_state"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    -I"$ext_components_path/cp0_lvgl/include" \
    -I"${CARDPUTERZERO_SDK_PATH:-$ext_components_path/../SDK}/github_source/eventpp/include" \
    "$(dirname "$0")/test_catalog_controller.cpp" \
    "$(dirname "$0")/../main/interface/appstore_client.cpp" \
    "$(dirname "$0")/../main/interface/appstore_protocol.cpp" \
    "$(dirname "$0")/../main/ui/catalog_controller.cpp" \
    "$(dirname "$0")/../main/ui/catalog_state.cpp" \
    "$(dirname "$0")/../main/ui/search_state.cpp" \
    "$(dirname "$0")/../main/ui/share_code_state.cpp" \
    "$(dirname "$0")/../main/ui/status_message_state.cpp" \
    "$(dirname "$0")/../main/interface/appstore_text.cpp" \
    -o "$build_dir/test_catalog_controller"
"$build_dir/test_catalog_controller"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/backend" \
    -I"$(dirname "$0")/../main/include" -I"$(dirname "$0")/../main/ui" \
    -I"$ext_components_path/cp0_lvgl/include" \
    -I"${CARDPUTERZERO_SDK_PATH:-$ext_components_path/../SDK}/github_source/eventpp/include" \
    -isystem "${CARDPUTERZERO_SDK_PATH:-$ext_components_path/../SDK}/components/utilities/include" \
    "$(dirname "$0")/test_update_checker.cpp" \
    "$(dirname "$0")/../main/interface/appstore_client.cpp" \
    "$(dirname "$0")/../main/interface/appstore_text.cpp" \
    "$(dirname "$0")/../main/interface/appstore_protocol.cpp" \
    -o "$build_dir/test_update_checker"
"$build_dir/test_update_checker"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    "$(dirname "$0")/test_status_message_state.cpp" \
    "$(dirname "$0")/../main/ui/status_message_state.cpp" \
    -o "$build_dir/test_status_message_state"
"$build_dir/test_status_message_state"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    "$(dirname "$0")/test_async_job_slot.cpp" \
    -o "$build_dir/test_async_job_slot"
"$build_dir/test_async_job_slot"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/interface" \
    "$(dirname "$0")/test_shared_registry_store.cpp" \
    "$(dirname "$0")/../main/interface/shared_registry_store.cpp" \
    -o "$build_dir/test_shared_registry_store"
"$build_dir/test_shared_registry_store"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_registry_persistence_service.cpp" \
    "$(dirname "$0")/../main/ui/registry_persistence_service.cpp" \
    "$(dirname "$0")/../main/ui/registry_ui_state.cpp" \
    "$(dirname "$0")/../main/interface/shared_registry_store.cpp" \
    -o "$build_dir/test_registry_persistence_service"
"$build_dir/test_registry_persistence_service"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_package_job_state.cpp" \
    "$(dirname "$0")/../main/ui/package_job_state.cpp" \
    "$(dirname "$0")/../main/interface/appstore_protocol.cpp" \
    -o "$build_dir/test_package_job_state"
"$build_dir/test_package_job_state"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_search_state.cpp" \
    "$(dirname "$0")/../main/ui/search_state.cpp" \
    "$(dirname "$0")/../main/interface/appstore_text.cpp" \
    -o "$build_dir/test_search_state"
"$build_dir/test_search_state"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_registry_ui_state.cpp" \
    "$(dirname "$0")/../main/ui/registry_ui_state.cpp" \
    -o "$build_dir/test_registry_ui_state"
"$build_dir/test_registry_ui_state"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_registry_controller.cpp" \
    "$(dirname "$0")/../main/ui/registry_controller.cpp" \
    "$(dirname "$0")/../main/ui/appstore_task_service.cpp" \
    "$(dirname "$0")/../main/ui/registry_ui_state.cpp" \
    "$(dirname "$0")/../main/ui/status_message_state.cpp" \
    "$(dirname "$0")/../main/interface/appstore_protocol.cpp" \
    -o "$build_dir/test_registry_controller"
"$build_dir/test_registry_controller"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_confirmation_state.cpp" \
    "$(dirname "$0")/../main/ui/confirmation_state.cpp" \
    "$(dirname "$0")/../main/interface/appstore_protocol.cpp" \
    -o "$build_dir/test_confirmation_state"
"$build_dir/test_confirmation_state"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_detail_media_state.cpp" \
    "$(dirname "$0")/../main/ui/detail_media_state.cpp" \
    -o "$build_dir/test_detail_media_state"
"$build_dir/test_detail_media_state"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_detail_action_controller.cpp" \
    "$(dirname "$0")/../main/ui/detail_action_controller.cpp" \
    "$(dirname "$0")/../main/ui/catalog_state.cpp" \
    "$(dirname "$0")/../main/ui/confirmation_state.cpp" \
    "$(dirname "$0")/../main/ui/detail_media_state.cpp" \
    "$(dirname "$0")/../main/ui/package_job_state.cpp" \
    "$(dirname "$0")/../main/ui/status_message_state.cpp" \
    "$(dirname "$0")/../main/interface/appstore_protocol.cpp" \
    -o "$build_dir/test_detail_action_controller"
"$build_dir/test_detail_action_controller"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_share_code_state.cpp" \
    "$(dirname "$0")/../main/ui/share_code_state.cpp" \
    -o "$build_dir/test_share_code_state"
"$build_dir/test_share_code_state"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_exit_controller.cpp" \
    "$(dirname "$0")/../main/ui/exit_controller.cpp" \
    -o "$build_dir/test_exit_controller"
"$build_dir/test_exit_controller"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_appstore_lifecycle.cpp" \
    "$(dirname "$0")/../main/ui/appstore_lifecycle.cpp" \
    "$(dirname "$0")/../main/ui/exit_controller.cpp" \
    "$(dirname "$0")/../main/ui/package_job_state.cpp" \
    "$(dirname "$0")/../main/interface/appstore_protocol.cpp" \
    -o "$build_dir/test_appstore_lifecycle"
"$build_dir/test_appstore_lifecycle"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_task_coordinator.cpp" \
    -o "$build_dir/test_task_coordinator"
"$build_dir/test_task_coordinator"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/interface" \
    "$(dirname "$0")/test_detached_worker_launcher.cpp" \
    -o "$build_dir/test_detached_worker_launcher"
"$build_dir/test_detached_worker_launcher"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_package_job_service.cpp" \
    "$(dirname "$0")/../main/ui/package_job_service.cpp" \
    "$(dirname "$0")/../main/ui/package_job_state.cpp" \
    "$(dirname "$0")/../main/interface/appstore_protocol.cpp" \
    -o "$build_dir/test_package_job_service"
"$build_dir/test_package_job_service"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_package_operation_controller.cpp" \
    "$(dirname "$0")/../main/ui/package_operation_controller.cpp" \
    "$(dirname "$0")/../main/ui/package_job_service.cpp" \
    "$(dirname "$0")/../main/ui/package_job_state.cpp" \
    "$(dirname "$0")/../main/ui/confirmation_state.cpp" \
    "$(dirname "$0")/../main/ui/status_message_state.cpp" \
    "$(dirname "$0")/../main/interface/appstore_protocol.cpp" \
    -o "$build_dir/test_package_operation_controller"
"$build_dir/test_package_operation_controller"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_appstore_task_service.cpp" \
    "$(dirname "$0")/../main/ui/appstore_task_service.cpp" \
    -o "$build_dir/test_appstore_task_service"
"$build_dir/test_appstore_task_service"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_appstore_request_coordinator.cpp" \
    "$(dirname "$0")/../main/ui/appstore_request_coordinator.cpp" \
    "$(dirname "$0")/../main/ui/appstore_task_service.cpp" \
    "$(dirname "$0")/../main/ui/catalog_controller.cpp" \
    "$(dirname "$0")/../main/ui/catalog_state.cpp" \
    "$(dirname "$0")/../main/ui/confirmation_state.cpp" \
    "$(dirname "$0")/../main/ui/detail_action_controller.cpp" \
    "$(dirname "$0")/../main/ui/detail_media_state.cpp" \
    "$(dirname "$0")/../main/ui/package_job_state.cpp" \
    "$(dirname "$0")/../main/ui/search_state.cpp" \
    "$(dirname "$0")/../main/ui/share_code_state.cpp" \
    "$(dirname "$0")/../main/ui/status_message_state.cpp" \
    "$(dirname "$0")/../main/interface/appstore_protocol.cpp" \
    -o "$build_dir/test_appstore_request_coordinator"
"$build_dir/test_appstore_request_coordinator"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_sync_controller.cpp" \
    "$(dirname "$0")/../main/ui/sync_controller.cpp" \
    "$(dirname "$0")/../main/ui/appstore_task_service.cpp" \
    "$(dirname "$0")/../main/ui/status_message_state.cpp" \
    "$(dirname "$0")/../main/interface/appstore_protocol.cpp" \
    -o "$build_dir/test_sync_controller"
"$build_dir/test_sync_controller"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_appstore_session_state.cpp" \
    -o "$build_dir/test_appstore_session_state"
"$build_dir/test_appstore_session_state"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_appstore_view_model_factory.cpp" \
    "$(dirname "$0")/../main/ui/appstore_view_model_factory.cpp" \
    "$(dirname "$0")/../main/ui/catalog_state.cpp" \
    "$(dirname "$0")/../main/ui/detail_media_state.cpp" \
    "$(dirname "$0")/../main/ui/registry_ui_state.cpp" \
    "$(dirname "$0")/../main/ui/search_state.cpp" \
    "$(dirname "$0")/../main/ui/status_message_state.cpp" \
    -o "$build_dir/test_appstore_view_model_factory"
"$build_dir/test_appstore_view_model_factory"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/interface" -I"$(dirname "$0")/../main/ui" \
    -I"$ext_components_path/cp0_lvgl/include" \
    "$(dirname "$0")/test_appstore_input_controller.cpp" \
    "$(dirname "$0")/../main/ui/appstore_input_controller.cpp" \
    "$(dirname "$0")/../main/ui/catalog_controller.cpp" \
    "$(dirname "$0")/../main/ui/catalog_state.cpp" \
    "$(dirname "$0")/../main/ui/confirmation_state.cpp" \
    "$(dirname "$0")/../main/ui/detail_action_controller.cpp" \
    "$(dirname "$0")/../main/ui/detail_media_state.cpp" \
    "$(dirname "$0")/../main/ui/exit_controller.cpp" \
    "$(dirname "$0")/../main/ui/package_job_state.cpp" \
    "$(dirname "$0")/../main/ui/registry_controller.cpp" \
    "$(dirname "$0")/../main/ui/registry_ui_state.cpp" \
    "$(dirname "$0")/../main/ui/search_state.cpp" \
    "$(dirname "$0")/../main/ui/share_code_state.cpp" \
    "$(dirname "$0")/../main/ui/status_message_state.cpp" \
    "$(dirname "$0")/../main/ui/sync_controller.cpp" \
    "$(dirname "$0")/../main/ui/appstore_task_service.cpp" \
    "$(dirname "$0")/../main/interface/appstore_protocol.cpp" \
    -o "$build_dir/test_appstore_input_controller"
"$build_dir/test_appstore_input_controller"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/ui" \
    -I"$ext_components_path/cp0_lvgl/include" \
    "$(dirname "$0")/test_system_status_state.cpp" \
    -o "$build_dir/test_system_status_state"
"$build_dir/test_system_status_state"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/ui" \
    -I"$ext_components_path/cp0_lvgl/include" \
    "$(dirname "$0")/test_system_status_controller.cpp" \
    "$(dirname "$0")/../main/ui/system_status_controller.cpp" \
    -o "$build_dir/test_system_status_controller"
"$build_dir/test_system_status_controller"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -I"$(dirname "$0")/../main/ui" \
    "$(dirname "$0")/test_appstore_refresh_coordinator.cpp" \
    "$(dirname "$0")/../main/ui/appstore_refresh_coordinator.cpp" \
    -o "$build_dir/test_appstore_refresh_coordinator"
"$build_dir/test_appstore_refresh_coordinator"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror "$(dirname "$0")/test_job_output_buffer.cpp" -o "$build_dir/test_job_output_buffer"
"$build_dir/test_job_output_buffer"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror "$(dirname "$0")/test_startup_network_flow.cpp" -o "$build_dir/test_startup_network_flow"
"$build_dir/test_startup_network_flow"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror "$(dirname "$0")/test_job_shutdown_flow.cpp" -o "$build_dir/test_job_shutdown_flow"
"$build_dir/test_job_shutdown_flow"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror "$(dirname "$0")/test_low_battery_flow.cpp" -o "$build_dir/test_low_battery_flow"
"$build_dir/test_low_battery_flow"

# libcurl multi worker: dedicated worker thread, bounded concurrency and
# cancellation that takes effect while a transfer is waiting for its response.
repo_root=$(CDPATH= cd -- "$(dirname "$0")/../../.." && pwd)
sdk_version=""
sdk_version_file="$ext_components_path/cp0_lvgl/sdk_version.txt"
if [ -f "$sdk_version_file" ]; then
    sdk_version=$(tr -d '[:space:]' < "$sdk_version_file")
fi
curl_header_dir=""
if [ -n "$sdk_version" ] && [ -f "$repo_root/SDK/github_source/static_lib_$sdk_version/usr/include/aarch64-linux-gnu/curl/curl.h" ]; then
    curl_header_dir="$repo_root/SDK/github_source/static_lib_$sdk_version/usr/include/aarch64-linux-gnu/curl"
elif [ -f /usr/include/curl/curl.h ]; then
    curl_header_dir=/usr/include/curl
fi
curl_link_flags=""
install_report_test_flags=""
if [ -n "$curl_header_dir" ]; then
    for lib_dir in "/usr/lib/$(uname -m)-linux-gnu" /usr/lib64 /usr/lib /usr/local/lib; do
        if [ -f "$lib_dir/libcurl.so" ]; then
            curl_link_flags="-L$lib_dir -lcurl"
            break
        fi
        if [ -f "$lib_dir/libcurl.so.4" ]; then
            curl_link_flags="-L$lib_dir -l:libcurl.so.4"
            break
        fi
    done
fi
if [ -n "$curl_header_dir" ] && [ -n "$curl_link_flags" ]; then
    curl_include_root="$build_dir/curl-include"
    mkdir -p "$curl_include_root"
    rm -f "$curl_include_root/curl"
    ln -s "$curl_header_dir" "$curl_include_root/curl"
    ${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread -DAPPSTORE_USE_LIBCURL=1 \
        -I"$curl_include_root" \
        "$(dirname "$0")/test_curl_multi.cpp" \
        "$(dirname "$0")/../main/backend/appstore_curl_multi.cpp" \
        $curl_link_flags \
        -o "$build_dir/test_curl_multi"
    "$build_dir/test_curl_multi"
    ${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -fsyntax-only \
        -DAPPSTORE_USE_LIBCURL=1 \
        -I"$curl_include_root" \
        -I"$(dirname "$0")/../main/backend" \
        -isystem "${CARDPUTERZERO_SDK_PATH:-$(dirname "$0")/../../../SDK}/components/utilities/include" \
        "$(dirname "$0")/../main/backend/appstore_install_report.cpp"
    install_report_test_flags="-DAPPSTORE_USE_LIBCURL=1 -I$curl_include_root $curl_link_flags"
else
    echo "curl multi worker tests skipped: libcurl headers/library not found"
fi

${CXX:-g++} -std=c++17 -Wall -Wextra -Werror \
    -isystem "$(dirname "$0")/../../../SDK/components/utilities/include" \
    "$(dirname "$0")/test_native_backend.cpp" -o "$build_dir/test_native_backend"
sdk_root="${CARDPUTERZERO_SDK_PATH:-$ext_components_path/../SDK}"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -fsyntax-only \
    -I"$(dirname "$0")/../main/backend" -I"$(dirname "$0")/../main/interface" \
    -I"$(dirname "$0")/../main/include" -I"$(dirname "$0")/../main/ui" \
    -I"$ext_components_path/cp0_lvgl/include" \
    -I"$sdk_root/github_source/eventpp/include" \
    -isystem "$sdk_root/components/utilities/include" \
    "$(dirname "$0")/../main/backend/appstore_native.cpp"
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -fsyntax-only \
    -I"$(dirname "$0")/../main/backend" -I"$(dirname "$0")/../main/interface" \
    -I"$(dirname "$0")/../main/include" -I"$(dirname "$0")/../main/ui" \
    -I"$ext_components_path/cp0_lvgl/include" \
    -I"$sdk_root/github_source/eventpp/include" \
    -isystem "$sdk_root/components/utilities/include" \
    "$(dirname "$0")/../main/interface/appstore_client.cpp"
install_report_wrap_flags=""
if [ -n "$install_report_test_flags" ]; then
    install_report_wrap_flags="-Wl,--wrap=curl_easy_init -Wl,--wrap=curl_easy_cleanup -Wl,--wrap=curl_slist_append -Wl,--wrap=curl_slist_free_all -Wl,--wrap=curl_easy_setopt -Wl,--wrap=curl_multi_init -Wl,--wrap=curl_multi_cleanup -Wl,--wrap=curl_multi_add_handle -Wl,--wrap=curl_multi_perform -Wl,--wrap=curl_multi_poll"
fi
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread \
    -I"$(dirname "$0")/../main/backend" \
    -isystem "$sdk_root/components/utilities/include" \
    "$(dirname "$0")/test_install_report.cpp" \
    "$(dirname "$0")/../main/backend/appstore_install_report.cpp" \
    $install_report_test_flags \
    $install_report_wrap_flags \
    -lcrypto -o "$build_dir/test_install_report"
"$build_dir/test_install_report"
if [ -n "$install_report_test_flags" ]; then
    ${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -Wno-unused-function -pthread -DAPPSTORE_USE_LIBCURL=1 \
        -I"$curl_include_root" \
        -I"$(dirname "$0")/../main/backend" -I"$(dirname "$0")/../main/interface" \
        -I"$(dirname "$0")/../main/include" -I"$(dirname "$0")/../main/ui" \
        -I"$ext_components_path/cp0_lvgl/include" \
        -I"$sdk_root/github_source/eventpp/include" \
        -isystem "$sdk_root/components/utilities/include" \
        "$(dirname "$0")/test_native_ui_async.cpp" \
        "$(dirname "$0")/../main/backend/appstore_native.cpp" \
        "$(dirname "$0")/../main/backend/appstore_install_report.cpp" \
        "$(dirname "$0")/../main/backend/appstore_curl_multi.cpp" \
        $curl_link_flags -lcrypto -o "$build_dir/test_native_ui_async"
    "$build_dir/test_native_ui_async"
else
    echo "native UI async report tests skipped: libcurl headers/library not found"
fi
native_binary="$(dirname "$0")/../dist/M5CardputerZero-AppStore"
native_arch=""
if [ -f "$native_binary" ]; then
    case "$(file -b "$native_binary")" in
        *aarch64*) native_arch=aarch64 ;;
        *x86-64*) native_arch=x86_64 ;;
    esac
fi
host_arch=$(uname -m)
if [ "$(uname -s)" != "Linux" ] || { [ -n "$native_arch" ] && [ "$native_arch" != "$host_arch" ]; }; then
    echo "native backend runtime tests skipped: ${native_arch:-native} binary on $host_arch $(uname -s)"
else
    "$build_dir/test_native_backend" "$native_binary"
    "$(dirname "$0")/test_native_backend.sh"
    if [ -n "$install_report_test_flags" ] && [ -x "$build_dir/test_native_ui_async" ]; then
        APPSTORE_UI_TEST_HARNESS="$build_dir/test_native_ui_async" \
            python3 "$(dirname "$0")/test_install_report_e2e.py" "$native_binary"
    else
        python3 "$(dirname "$0")/test_install_report_e2e.py" "$native_binary"
    fi
    python3 "$(dirname "$0")/test_install_report_handoff.py" "$native_binary"
    "$(dirname "$0")/test_package_repair_helper.sh" "$native_binary"
    "$(dirname "$0")/test_package_helper_detach.py" "$native_binary"
fi
