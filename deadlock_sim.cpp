

#include <iostream>
#include <iomanip>
#include <ctime>
#include <string>
#include "transaction_generator.h"
using namespace std;

// ---------- Printing helpers ----------

void printVector(const vector<int>& v) {
    for (int x : v) cout << setw(3) << x;
}

void printState(const SystemState& s) {
    cout << "Resources (total)    : "; printVector(s.total);     cout << "\n";
    cout << "Resources (available): "; printVector(s.available); cout << "\n\n";
    cout << "Transaction | Holds        | Waiting for\n";
    cout << "------------+--------------+-------------\n";
    for (const Transaction& t : s.transactions) {
        cout << "    T" << t.id << "      |";
        if (t.aborted) {
            cout << " (aborted)\n";
            continue;
        }
        printVector(t.allocation);
        cout << "  |";
        printVector(t.request);
        cout << "\n";
    }
    cout << "\n";
}

// ---------- Detection ----------


bool canFinish(const Transaction& t, const vector<int>& work) {
    for (size_t j = 0; j < work.size(); j++) {
        if (t.request[j] > work[j]) return false;
    }
    return true;
}

vector<int> detectDeadlock(const SystemState& s) {
    int n = s.numTransactions;
    int m = s.numResources;

    vector<int> work = s.available;    // free resources we can "use"
    vector<bool> finished(n, false);

    // Aborted transactions or ones holding nothing cannot be stuck
    for (int i = 0; i < n; i++) {
        bool holdsNothing = true;
        for (int j = 0; j < m; j++) {
            if (s.transactions[i].allocation[j] > 0) holdsNothing = false;
        }
        if (holdsNothing || s.transactions[i].aborted) finished[i] = true;
    }

    // Keep looking for a transaction that can finish
    bool progress = true;
    while (progress) {
        progress = false;
        for (int i = 0; i < n; i++) {
            if (!finished[i] && canFinish(s.transactions[i], work)) {
                for (int j = 0; j < m; j++) {
                    work[j] += s.transactions[i].allocation[j];  // give back
                }
                finished[i] = true;
                progress = true;
            }
        }
    }

    // Everyone still not finished is in a deadlock
    vector<int> deadlocked;
    for (int i = 0; i < n; i++) {
        if (!finished[i]) deadlocked.push_back(i);
    }
    return deadlocked;
}

// ---------- Recovery ----------


int totalHeld(const Transaction& t) {
    int sum = 0;
    for (int x : t.allocation) sum += x;
    return sum;
}

int chooseVictim(const SystemState& s, const vector<int>& deadlocked) {
    int victim = deadlocked[0];
    for (int i : deadlocked) {
        if (totalHeld(s.transactions[i]) < totalHeld(s.transactions[victim])) {
            victim = i;
        }
    }
    return victim;
}

void abortTransaction(SystemState& s, int index) {
    Transaction& t = s.transactions[index];
    for (int j = 0; j < s.numResources; j++) {
        s.available[j] += t.allocation[j];   // release what it held
        t.allocation[j] = 0;
        t.request[j] = 0;
    }
    t.aborted = true;
}

void recoverFromDeadlock(SystemState& s) {
    vector<int> deadlocked = detectDeadlock(s);
    int round = 1;

    while (!deadlocked.empty()) {
        cout << "Round " << round << ": deadlocked transactions =";
        for (int i : deadlocked) cout << " T" << s.transactions[i].id;
        cout << "\n";

        int victim = chooseVictim(s, deadlocked);
        cout << "  -> Aborting T" << s.transactions[victim].id
             << " (holds the fewest resources)\n\n";
        abortTransaction(s, victim);

        deadlocked = detectDeadlock(s);   // check again
        round++;
    }
}

// ---------- Main ----------

int main(int argc, char* argv[]) {
    unsigned seed = (argc > 1) ? (unsigned)stoi(argv[1]) : (unsigned)time(0);
    int numTransactions = 5;
    int numResources = 3;

    cout << "Seed = " << seed << "\n\n";
    SystemState s = generateTransactions(numTransactions, numResources, seed);

    cout << "=== Initial state ===\n";
    printState(s);

    vector<int> deadlocked = detectDeadlock(s);
    if (deadlocked.empty()) {
        cout << "No deadlock found. Try another seed.\n";
        return 0;
    }

    cout << "DEADLOCK DETECTED!\n\n";
    recoverFromDeadlock(s);

    cout << "=== State after recovery ===\n";
    printState(s);
    cout << "Deadlock resolved.\n";
    return 0;
}
