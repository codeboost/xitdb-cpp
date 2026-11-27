// A bank ledger, written with the high-level API in xitdb-api.hpp. It is the
// same program as ledger.cpp, which uses the low-level one, and prints the
// same thing. Each transfer is a transaction, so one that fails leaves no
// trace, and every balance the ledger ever had can still be read.
//
//   zig build ledger-api
//
// Layout: each moment of the Store is a map
//
//   "note"  -> what happened, such as "alice -> bob 30.00"
//   "alice" -> uint, balance in cents
//   "bob"   -> uint
//   "carol" -> uint

#include "xitdb-api.hpp"

#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace xitdb::core; // get, assoc, update, ...

static const char *const accounts[] = {"alice", "bob", "carol"};

static std::string money(uint64_t cents) {
    return std::to_string(cents / 100) + "." + (cents % 100 < 10 ? "0" : "") + std::to_string(cents % 100);
}

static uint64_t balanceIn(const xitdb::View &moment, const char *account) { return get(moment, account).as<uint64_t>(); }

static void transfer(xitdb::Store &db, const char *from, const char *to, uint64_t cents) {
    // The new moment starts as the last one, and the lambda changes it.
    // Nobody sees any of it until the lambda returns.
    db.transact([&](xitdb::Draft m) {
        assoc(m, "note", std::string(from) + " -> " + to + " " + money(cents));

        // credit first, then check: if the check fails, the credit that was
        // already written is thrown away along with everything else
        update(m, to, [&](uint64_t balance) { return balance + cents; });
        const uint64_t available = get(m, from).as<uint64_t>();
        if (available < cents) throw std::runtime_error("insufficient funds");
        assoc(m, from, available - cents);
    });
}

int main() {
    try {
        // in memory, so that nothing is left behind. Store::open("ledger.db")
        // works the same way.
        xitdb::Store db = xitdb::Store::memory();

        // unsigned literals, so the balances are stored as uints
        db.reset(xitdb::Map{{"note", "open accounts"}, {"alice", 10000u}, {"bob", 5000u}, {"carol", 0u}});
        transfer(db, "alice", "bob", 3000);
        transfer(db, "bob", "carol", 4500);
        transfer(db, "carol", "alice", 500);

        try {
            transfer(db, "bob", "carol", 50000);
        } catch (const std::runtime_error &err) {
            std::cout << "bob -> carol 500.00 failed: " << err.what() << ". carol had been credited,\n"
                      << "but nothing was committed: the ledger still has " << db.count() << " moments.\n\n";
        }

        // The history is the audit log: every moment is still there, whole.
        unsigned long long i = 0;
        for (xitdb::View moment : db.history()) {
            std::printf("moment %llu  %-20s", i++, get(moment, "note").as<std::string>().c_str());
            for (const char *account : accounts) std::printf("  %s %7s", account, money(balanceIn(moment, account)).c_str());
            std::printf("\n");
        }

        // "What was alice's balance after each transaction?" needs no
        // temporal columns: it's a read of each moment.
        std::cout << "\nalice over time:";
        for (xitdb::View moment : db.history()) std::cout << " " << money(balanceIn(moment, "alice"));

        // and money is never created or destroyed, at any moment
        std::cout << "\ntotal at each moment:";
        for (xitdb::View moment : db.history()) {
            uint64_t total = 0;
            for (const char *account : accounts) total += balanceIn(moment, account);
            std::cout << " " << money(total);
        }
        std::cout << "\n";
    } catch (const std::exception &err) {
        std::cerr << "error: " << err.what() << "\n";
        return 1;
    }
    return 0;
}
