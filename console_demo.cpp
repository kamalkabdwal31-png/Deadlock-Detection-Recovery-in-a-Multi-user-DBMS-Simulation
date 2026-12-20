// Deadlock Detection & Recovery in a Multi-user Banking System (C++)
//
// Compile:  g++ -std=c++17 -pthread bank_deadlock.cpp -o bank
// Run:      ./bank          -> Detection + Recovery (Wait-For Graph)
//           ./bank avoid    -> Avoidance (Wait-Die)
//
// Each customer is a thread. A money transfer is a transaction:
//   1. lock the sender's account, take the money out
//   2. lock the receiver's account, put the money in
//   3. commit (release both locks)
// Two customers sending money to each other at the same time can deadlock.

#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>
using namespace std;
using namespace chrono;

// ---------- Simple helpers ----------
mutex printMutex;                         // so lines from different threads don't mix
void say(const string& s) {
    lock_guard<mutex> g(printMutex);
    cout << s << endl;
}
void sleepMs(int ms) { this_thread::sleep_for(milliseconds(ms)); }

// ---------- The bank data ----------
const int N = 4;
string names[N]   = {"Alice", "Bob", "Carol", "Dave"};
int    balance[N] = {5000, 3000, 7000, 2000};   // account i belongs to names[i]

// ---------- Lock manager: gives exclusive locks on accounts ----------
class LockManager {
public:
    bool avoidMode = false;               // true = Wait-Die, false = detect and recover
    int  deadlocksFound = 0;
    int  aborts = 0;

    // Try to lock one account for a transaction.
    // Returns true when the lock is granted, false when the transaction must abort.
    bool lockAccount(int txn, int acct) {
        unique_lock<mutex> lk(m);
        while (true) {
            if (victims.count(txn)) {                 // chosen as deadlock victim
                waitingFor.erase(txn);
                return false;
            }
            auto it = owner.find(acct);
            if (it == owner.end() || it->second == txn) {   // account is free
                owner[acct] = txn;
                waitingFor.erase(txn);
                return true;
            }
            // Account is held by another transaction (it->second).
            // Wait-Die rule: an older transaction (smaller id) may wait,
            // a younger one "dies" (aborts) so a cycle can never form.
            if (avoidMode && txn > it->second) {
                waitingFor.erase(txn);
                return false;
            }
            waitingFor[txn] = acct;                   // write down: txn waits for acct
            cv.wait_for(lk, milliseconds(200));       // sleep until woken or 200 ms pass
        }
    }

    // Release every lock held by this transaction.
    void unlockAll(int txn) {
        lock_guard<mutex> lk(m);
        for (auto it = owner.begin(); it != owner.end();) {
            if (it->second == txn) it = owner.erase(it);
            else ++it;
        }
        waitingFor.erase(txn);
        victims.erase(txn);
        cv.notify_all();                              // wake up waiting transactions
    }

    // Look for a deadlock once. If there is one, pick a victim.
    void detectDeadlock() {
        lock_guard<mutex> lk(m);
        // Wait-For Graph: txn A -> txn B means "A waits for a lock that B holds".
        // Every transaction waits for at most one account, so we just follow the chain.
        for (auto& w : waitingFor) {
            vector<int> path;
            int cur = w.first;
            while (true) {
                auto pos = find(path.begin(), path.end(), cur);
                if (pos != path.end()) {                      // came back to a node: CYCLE
                    vector<int> cycle(pos, path.end());
                    handleCycle(cycle);
                    return;
                }
                path.push_back(cur);
                auto wf = waitingFor.find(cur);
                if (wf == waitingFor.end()) break;            // cur is not waiting: no cycle here
                auto ow = owner.find(wf->second);
                if (ow == owner.end() || ow->second == cur) break;
                cur = ow->second;                             // follow the edge
            }
        }
    }

private:
    mutex m;
    condition_variable cv;
    map<int, int> owner;        // account -> transaction that holds the lock
    map<int, int> waitingFor;   // transaction -> account it is waiting for
    set<int> victims;           // transactions told to abort

    void handleCycle(const vector<int>& cycle) {
        for (int t : cycle) if (victims.count(t)) return;     // already being handled
        string text;
        for (int t : cycle) text += "T" + to_string(t) + " -> ";
        text += "T" + to_string(cycle[0]);
        int victim = *max_element(cycle.begin(), cycle.end()); // youngest = least work done
        victims.insert(victim);
        deadlocksFound++;
        say("   *** DEADLOCK found: " + text + "   victim = T" + to_string(victim));
        cv.notify_all();
    }
};

LockManager lm;
atomic<int> nextTxn{1};
mutex statsMutex;

// ---------- One money transfer (a transaction) ----------
void transfer(int from, int to, int amount) {
    int txn = nextTxn++;        // id doubles as timestamp: smaller id = older
    string tag = "T" + to_string(txn) + " (" + names[from] + " -> " + names[to] +
                 ", Rs " + to_string(amount) + ")";
    while (true) {              // retry loop: an aborted transaction starts again
        say(tag + " BEGIN");
        bool committed = false;
        bool debited = false;

        if (lm.lockAccount(txn, from)) {
            if (balance[from] < amount) {
                lm.unlockAll(txn);
                say(tag + " FAILED: not enough balance");
                return;
            }
            balance[from] -= amount;    // step 1: take money out
            debited = true;
            sleepMs(300);               // pretend the database is doing other work
            if (lm.lockAccount(txn, to)) {
                balance[to] += amount;  // step 2: put money in
                committed = true;
            }
        }

        if (committed) {
            lm.unlockAll(txn);
            say(tag + " COMMITTED");
            return;
        }
        // Aborted: ROLLBACK, put the money back, release locks, try again later.
        if (debited) balance[from] += amount;
        lm.unlockAll(txn);
        { lock_guard<mutex> g(statsMutex); lm.aborts++; }
        say(tag + " ROLLED BACK, will retry");
        static thread_local mt19937 rng(random_device{}());
        sleepMs(200 + rng() % 400);
    }
}

// ---------- A customer: makes a few transfers ----------
void customer(int me) {
    mt19937 rng(random_device{}());
    for (int i = 0; i < 3; i++) {
        int other = rng() % N;
        if (other == me) other = (me + 1) % N;
        int amount = 100 * (1 + rng() % 5);
        transfer(me, other, amount);
        sleepMs(rng() % 200);
    }
}

int main(int argc, char* argv[]) {
    if (argc > 1 && string(argv[1]) == "avoid") lm.avoidMode = true;
    cout << "Mode: " << (lm.avoidMode ? "Avoidance (Wait-Die)" : "Detection + Recovery (Wait-For Graph)") << "\n\n";

    int before = 0;
    for (int i = 0; i < N; i++) before += balance[i];

    // The detector thread checks for deadlocks every 500 ms.
    atomic<bool> running{true};
    thread detector([&] {
        while (running) {
            sleepMs(500);
            if (!lm.avoidMode) lm.detectDeadlock();
        }
    });

    vector<thread> users;
    for (int i = 0; i < N; i++) users.emplace_back(customer, i);
    for (auto& t : users) t.join();
    running = false;
    detector.join();

    cout << "\n------ Final result ------\n";
    int after = 0;
    for (int i = 0; i < N; i++) {
        cout << names[i] << ": Rs " << balance[i] << "\n";
        after += balance[i];
    }
    cout << "Total money before: Rs " << before << ", after: Rs " << after
         << (before == after ? "  (correct, no money lost)" : "  (ERROR!)") << "\n";
    cout << "Deadlocks detected: " << lm.deadlocksFound << "\n";
    cout << "Transactions rolled back: " << lm.aborts << "\n";
    return 0;
}
