// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/nx/content.h"

#include <optional>
#include <utility>

#include "biwa/core/hex.h"

namespace biwa::nx {

TicketMap ReadTickets(const Pfs0& package, const TicketErrorFn& on_error) {
    TicketMap tickets;
    for (const Pfs0Entry& entry : package.entries()) {
        if (!entry.name.ends_with(".tik")) {
            continue;
        }
        const Result<StoragePtr> storage = package.OpenEntry(entry);
        const Result<Ticket> ticket =
            storage ? ReadTicket(**storage) : Result<Ticket>(std::unexpected(storage.error()));
        if (!ticket) {
            on_error(entry.name, ticket.error());
            continue;
        }
        tickets.emplace(ToHex(ticket->rights_id), *ticket);
    }
    return tickets;
}

namespace {

// The AES-CTR key for the sections of `header`, if any of them need one.
Result<std::optional<Aes128Key>> SectionKey(const NcaHeader& header, const NcaSection& section, const KeySet& keys,
                                            const TicketMap& tickets) {
    if (section.encryption == NcaEncryption::kNone) {
        return std::optional<Aes128Key>();
    }
    const auto ticket = tickets.find(ToHex(header.rights_id));
    const Result<Aes128Key> key = NcaCtrKey(header, keys, ticket == tickets.end() ? nullptr : &ticket->second);
    if (!key) {
        return std::unexpected(key.error());
    }
    return std::optional<Aes128Key>(*key);
}

}  // namespace

Result<StoragePtr> OpenSectionFs(const StoragePtr& nca, const NcaHeader& header, const NcaSection& section,
                                 const KeySet& keys, const TicketMap& tickets, HashCheck check) {
    const Result<std::optional<Aes128Key>> key = SectionKey(header, section, keys, tickets);
    if (!key) {
        return std::unexpected(key.error());
    }
    Result<StoragePtr> decrypted = OpenNcaSection(nca, section, *key);
    if (!decrypted) {
        return decrypted;
    }
    return OpenSectionData(std::move(*decrypted), section, check);
}

}  // namespace biwa::nx
