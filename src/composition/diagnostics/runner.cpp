#include "runner.h"

#include <cstdlib>
#include <exception>
#include <optional>
#include <variant>

#include "application/requests.h"
#include "cli/presenter.h"
#include "composition/diagnostics/commands.h"
#include "composition/diagnostics/config.h"
#include "composition/diagnostics/dns.h"
#include "composition/shared/process_logging.h"

namespace {

struct DiagnosticDispatcher {
    const composition::detail::ProcessLogging& logging;

    [[nodiscard]] int operator()(const app::DriverListRequest& r) const {
        return composition::detail::run_driver_list(r);
    }

    [[nodiscard]] int operator()(const app::DriverInfoRequest& r) const {
        return composition::detail::run_driver_info(r);
    }

    [[nodiscard]] int operator()(const app::InterfaceListRequest& r) const {
        return composition::detail::run_interface_list(r);
    }

    [[nodiscard]] int operator()(const app::InterfaceIpRequest& r) const {
        return composition::detail::run_interface_ip(r);
    }

    [[nodiscard]] int operator()(const app::DnsResolveRequest& r) const {
        return composition::detail::run_dns_resolve(r, logging);
    }

    [[nodiscard]] int operator()(const app::DnsResolverRequest& r) const {
        return composition::detail::run_dns_resolver(r);
    }

    [[nodiscard]] int operator()(const app::ConfigShowRequest& r) const {
        return composition::detail::run_config_show(r);
    }

    [[nodiscard]] int operator()(const app::ConfigTestRequest& r) const {
        return composition::detail::run_config_test(r, logging);
    }

    [[nodiscard]] int operator()(const app::InfoRequest& r) const { return composition::detail::run_info(r); }
};

[[nodiscard]] bool is_quiet_config_test(const app::DiagnosticRequest& request) noexcept {
    const auto* test = std::get_if<app::ConfigTestRequest>(&request);
    return test != nullptr && test->quiet;
}

[[nodiscard]] int execute_diagnostic(const app::DiagnosticRequest& request,
                                     const composition::detail::ProcessLogging& logging) {
    try {
        return std::visit(DiagnosticDispatcher{logging}, request);
    } catch (const std::exception& error) {
        return cli::present_error(error);
    }
}

}  // namespace

int composition::run_diagnostic(const app::DiagnosticRequest& request, const std::optional<app::LogLevel> log_level) {
    try {
        if (is_quiet_config_test(request)) {
            const auto logging = composition::detail::ProcessLogging::silent();
            return execute_diagnostic(request, logging);
        }
        const composition::detail::ProcessLogging logging{log_level.value_or(app::LogLevel::WARN)};
        return execute_diagnostic(request, logging);
    } catch (const std::exception& error) {
        composition::detail::report_bootstrap_failure(error);
        return EXIT_FAILURE;
    }
}
