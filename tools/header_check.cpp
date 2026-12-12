// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Compiles every public header and instantiates the header-only templates, so that the compiler's warnings and
// reloco-tidy see code that no library source includes. Built as part of the development build
// (jplcz_microlinker_header_check) and listed in the jplcz_microlinker_tidy target.

#include <microlinker/arch/arch.hpp>
#include <microlinker/arch/host.hpp>
#include <microlinker/config.hpp>
#include <microlinker/elf/constants.hpp>
#include <microlinker/elf/elf_file.hpp>
#include <microlinker/loader_config.hpp>
#include <microlinker/log.hpp>
#include <microlinker/os/backend.hpp>
#include <microlinker/os/backend_archetype.hpp>
#include <microlinker/panic.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/tls/static_tls.hpp>

#if defined(__linux__)
#include <microlinker/os/linux.hpp>
#endif

#include <reloco/error.hpp>
#include <reloco/value_ref.hpp>

#include <cstddef>

template class microlinker::tls::static_tls_layout<microlinker::arch::arch_id::x86>;
template class microlinker::tls::static_tls_layout<microlinker::arch::arch_id::x86_64>;
template class microlinker::tls::static_tls_layout<microlinker::arch::arch_id::arm>;
template class microlinker::tls::static_tls_layout<microlinker::arch::arch_id::aarch64>;
template class microlinker::tls::static_tls_layout<microlinker::arch::arch_id::riscv32>;
template class microlinker::tls::static_tls_layout<microlinker::arch::arch_id::riscv64>;

template class microlinker::log::logger<microlinker::os::archetype_backend_tag>;

namespace microlinker::header_check {

/// Instantiates the logger's formatting path and the panic installer against the archetype backend.
void instantiate(reloco::value_ref<os::os_backend_traits<os::archetype_backend_tag>::context_type> ctx) noexcept {
  const log::logger<os::archetype_backend_tag> logger{ctx, log::level::trace};
  logger.trace("{} {}", 1, "two");
  logger.debug("{}", std::size_t{3});
  logger.info("plain");
  logger.warn("{:#x}", 0x10U);
  logger.error("{}", true);
  install_panic_backend<os::archetype_backend_tag>(ctx);
}

} // namespace microlinker::header_check
