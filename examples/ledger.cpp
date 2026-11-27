// A bank ledger. Each transfer is a transaction, so one that fails leaves
// no trace, and every balance the ledger ever had can still be read.
//
//   zig build ledger
//
// Layout:
//
//   ArrayList, one moment per transaction
//     HashMap
//       "note"  -> what happened, such as "alice -> bob 30.00"
//       "alice" -> uint, balance in cents
//       "bob"   -> uint
//       "carol" -> uint

#include "xitdb.hpp"

#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>

using xitdb::sha1;

static const char *const accounts[] = {"alice", "bob", "carol"};

static std::string money(uint64_t cents) {
    return std::to_string(cents / 100) + "." + (cents % 100 < 10 ? "0" : "") + std::to_string(cents % 100);
}

// works on a moment being written (WriteHashMap) and on a past one (ReadHashMap)
template <class Map>
static uint64_t balance(const Map &moment, const char *account) {
    return moment.getCursor(sha1(account))->readUint();
}

static void transfer(const xitdb::WriteArrayList &history, const char *from, const char *to, uint64_t cents) {
    // The new moment starts as a copy of the last one, and the lambda
    // changes it. Nobody sees any of it until the lambda returns.
    history.appendContext(history.getSlot(-1), [&](xitdb::WriteCursor &cursor) {
        const xitdb::WriteHashMap moment(cursor);
        moment.put(sha1("note"), std::string(from) + " -> " + to + " " + money(cents));

        // credit first, then check: if the check fails, the credit that was
        // already written is thrown away along with everything else
        moment.put(sha1(to), xitdb::Uint{balance(moment, to) + cents});
        const uint64_t available = balance(moment, from);
        if (available < cents) throw std::runtime_error("insufficient funds");
        moment.put(sha1(from), xitdb::Uint{available - cents});
    });
}

int main() {
    try {
        // in memory, so that nothing is left behind. Database::openFile
        // works the same way.
        xitdb::Database db = xitdb::Database::openMemory();
        const xitdb::WriteArrayList history(db.rootCursor());

        history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
            const xitdb::WriteHashMap moment(cursor);
            moment.put(sha1("note"), "open accounts");
            moment.put(sha1("alice"), xitdb::Uint{10000});
            moment.put(sha1("bob"), xitdb::Uint{5000});
            moment.put(sha1("carol"), xitdb::Uint{0});
        });
        transfer(history, "alice", "bob", 3000);
        transfer(history, "bob", "carol", 4500);
        transfer(history, "carol", "alice", 500);

        try {
            transfer(history, "bob", "carol", 50000);
        } catch (const std::runtime_error &err) {
            std::cout << "bob -> carol 500.00 failed: " << err.what() << ". carol had been credited,\n"
                      << "but nothing was committed: the ledger still has " << history.count() << " moments.\n\n";
        }

        // The history is the audit log: every moment is still there, whole.
        const xitdb::ReadArrayList past = history.readOnly();
        for (uint64_t i = 0; i < past.count(); i++) {
            const xitdb::ReadHashMap moment(*past.getCursor(i));
            std::printf("moment %llu  %-20s", static_cast<unsigned long long>(i),
                        moment.getCursor(sha1("note"))->readBytes().c_str());
            for (const char *account : accounts) std::printf("  %s %7s", account, money(balance(moment, account)).c_str());
            std::printf("\n");
        }

        // "What was alice's balance after each transaction?" needs no
        // temporal columns: it's a read of each moment.
        std::cout << "\nalice over time:";
        for (const xitdb::ReadCursor &cursor : past.iterator()) {
            std::cout << " " << money(balance(xitdb::ReadHashMap(cursor), "alice"));
        }

        // and money is never created or destroyed, at any moment
        std::cout << "\ntotal at each moment:";
        for (const xitdb::ReadCursor &cursor : past.iterator()) {
            const xitdb::ReadHashMap moment(cursor);
            uint64_t total = 0;
            for (const char *account : accounts) total += balance(moment, account);
            std::cout << " " << money(total);
        }
        std::cout << "\n";
    } catch (const xitdb::Error &err) {
        std::cerr << "xitdb error: " << err.what() << "\n";
        return 1;
    }
    return 0;
}
