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
#include <microlinker/elf/dynamic.hpp>
#include <microlinker/elf/elf_file.hpp>
#include <microlinker/elf/image_view.hpp>
#include <microlinker/elf/symbols.hpp>
#include <microlinker/elf/versions.hpp>
#include <microlinker/loader_config.hpp>
#include <microlinker/log.hpp>
#include <microlinker/os/backend.hpp>
#include <microlinker/os/backend_archetype.hpp>
#include <microlinker/panic.hpp>
#include <microlinker/patch_bundle.hpp>
#include <microlinker/patchable.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/audit.hpp>
#include <microlinker/rtld/binding_cache.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/default_allocator.hpp>
#include <microlinker/rtld/ifunc.hpp>
#include <microlinker/rtld/image_signature.hpp>
#include <microlinker/rtld/live_patch.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld/lock.hpp>
#include <microlinker/rtld/map.hpp>
#include <microlinker/rtld/memory.hpp>
#include <microlinker/rtld/patch_loader.hpp>
#include <microlinker/rtld/relocate.hpp>
#include <microlinker/rtld/search.hpp>
#include <microlinker/rtld/startup.hpp>
#include <microlinker/rtld/tls.hpp>
#include <microlinker/rtld_abi.h>
#include <microlinker/tls/static_tls.hpp>

#if defined(__linux__)
#include <microlinker/os/linux.hpp>
#endif

#include <reloco/allocator.hpp>
#include <reloco/error.hpp>
#include <reloco/value_ref.hpp>

#include <cstddef>
#include <cstdint>

template class microlinker::tls::static_tls_layout<microlinker::arch::arch_id::x86>;
template class microlinker::tls::static_tls_layout<microlinker::arch::arch_id::x86_64>;
template class microlinker::tls::static_tls_layout<microlinker::arch::arch_id::arm>;
template class microlinker::tls::static_tls_layout<microlinker::arch::arch_id::aarch64>;
template class microlinker::tls::static_tls_layout<microlinker::arch::arch_id::riscv32>;
template class microlinker::tls::static_tls_layout<microlinker::arch::arch_id::riscv64>;

template class microlinker::log::logger<microlinker::os::archetype_backend_tag>;
template class microlinker::rtld::loader_lock<microlinker::os::archetype_backend_tag>;
template class microlinker::rtld::loader_heap<microlinker::os::archetype_backend_tag>;
template class microlinker::rtld::loader<microlinker::os::archetype_backend_tag>;
template class microlinker::rtld::live_patcher<microlinker::os::archetype_backend_tag>;
template class microlinker::rtld::patch_loader<microlinker::os::archetype_backend_tag>;

namespace microlinker::header_check {

/// Instantiates the logger's formatting path and the panic installer against the archetype backend.
void instantiate(reloco::value_ref<const os::os_backend_traits<os::archetype_backend_tag>::context_type> ctx) noexcept {
  const log::logger<os::archetype_backend_tag> logger{ctx, log::level::trace};
  logger.trace("{} {}", 1, "two");
  logger.debug("{}", std::size_t{3});
  logger.info("plain");
  logger.warn("{:#x}", 0x10U);
  logger.error("{}", true);
  RELOCO_UNSAFE("only instantiated, never run") { install_panic_backend<os::archetype_backend_tag>(ctx); }
}

/// Instantiates the mapper and the relocator against the archetype backend.
reloco::result<std::size_t>
instantiate_loader(reloco::value_ref<const os::os_backend_traits<os::archetype_backend_tag>::context_type> ctx,
                   os::os_backend_traits<os::archetype_backend_tag>::file_type file,
                   const elf::elf_file &elf) noexcept {
  rtld::loader_lock<os::archetype_backend_tag> lock(ctx);
  const rtld::loader_lock_guard<os::archetype_backend_tag> guard(lock);
  rtld::loader_heap<os::archetype_backend_tag> heap(ctx);
  rtld::mapped_image image = RELOCO_TRY(rtld::try_map_image<os::archetype_backend_tag>(ctx, file, elf, heap.ref()));
  RELOCO_UNSAFE("image was just mapped and stays mapped while view is used")
  const elf::image_view view = rtld::unsafe_image_view(image);
  const elf::dynamic_info dynamic = RELOCO_TRY(elf::dynamic_info::try_parse(view, image.dynamic.vaddr, image.dynamic.size));
  auto resolve = [](std::uint32_t, const elf::symbol &, rtld::symbol_lookup) noexcept
      -> reloco::result<rtld::symbol_binding> {
    return rtld::symbol_binding{};
  };
  const rtld::relocation_stats stats =
      RELOCO_TRY(rtld::try_relocate<arch::host_arch>(view, dynamic, image.load_bias, resolve));
  rtld::unmap_image<os::archetype_backend_tag>(ctx, image);
  return stats.relative;
}

} // namespace microlinker::header_check
