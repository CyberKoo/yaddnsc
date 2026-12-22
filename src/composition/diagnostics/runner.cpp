#include "runner.h"

#include <exception>
#include <optional>
#include <variant>

#include "application/requests.h"
#include "cli/presenter.h"
#include "composition/diagnostics/commands.h"
#include "composition/diagnostics/config.h"
#include "composition/diagnostics/dns.h"
#include "composition/shared/process_logging.hpp"

namespace {

template<typename... Fs>
struct Overloaded : Fs... {
    using Fs::operator()...;
};

[[nodiscard]] int dispatch(const app::DiagnosticRequest& request) {
    return std::visit(Overloaded{
                          [](const app::DriverListRequest& r) { return Composition::detail::run_driver_list(r); },
                          [](const app::DriverInfoRequest& r) { return Composition::detail::run_driver_info(r); },
                          [](const app::InterfaceListRequest& r) { return Composition::detail::run_interface_list(r); },
                          [](const app::InterfaceIpRequest& r) { return Composition::detail::run_interface_ip(r); },
                          [](const app::DnsResolveRequest& r) { return Composition::detail::run_dns_resolve(r); },
                          [](const app::DnsResolverRequest& r) { return Composition::detail::run_dns_resolver(r); },
                          [](const app::ConfigShowRequest& r) { return Composition::detail::run_config_show(r); },
                          [](const app::ConfigTestRequest& r) { return Composition::detail::run_config_test(r); },
                          [](const app::InfoRequest& r) { return Composition::detail::run_info(r); },
                      },
                      request);
}

}  // namespace

int Composition::run_diagnostic(const app::DiagnosticRequest& request, const std::optional<app::LogLevel> log_level) {
    const auto run_action = [&] {
        try {
            return dispatch(request);
        } catch (const std::exception& error) {
            return Cli::present_error(error);
        }
    };
    if (const auto* test = std::get_if<app::ConfigTestRequest>(&request); test != nullptr && test->quiet) {
        return Composition::internal::with_logging_off(run_action);
    }
    return Composition::internal::with_logging(log_level, run_action);
}
