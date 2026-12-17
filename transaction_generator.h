

#pragma once
#include <vector>
#include <cstdlib>
#include <algorithm>
using namespace std;

// One transaction (like one user running a query)
struct Transaction {
    int id;                  // Transaction number: 1, 2, 3...
    vector<int> allocation;  // How many of each resource it HOLDS now
    vector<int> request;     // How many of each resource it is WAITING for
    bool aborted = false;    // Set to true if recovery kills it
};

// The full state of the system
struct SystemState {
    int numTransactions;
    int numResources;
    vector<int> total;       // Total instances of each resource
    vector<int> available;   // Free instances right now
    vector<Transaction> transactions;
};

// Creates a random system.
// n = number of transactions, m = number of resource types
SystemState generateTransactions(int n, int m, unsigned seed) {
    srand(seed);

    SystemState s;
    s.numTransactions = n;
    s.numResources = m;
    s.total.assign(m, 0);
    s.available.assign(m, 0);

    // Step 1: each resource gets 2 to 5 instances
    for (int j = 0; j < m; j++) {
        s.total[j] = rand() % 4 + 2;
        s.available[j] = s.total[j];
    }

    // Step 2: give each transaction some resources it already holds
    for (int i = 0; i < n; i++) {
        Transaction t;
        t.id = i + 1;
        t.allocation.assign(m, 0);
        t.request.assign(m, 0);

        for (int j = 0; j < m; j++) {
            int maxGive = min(s.available[j], 2);   // hold at most 2
            int give = rand() % (maxGive + 1);      // 0..maxGive
            t.allocation[j] = give;
            s.available[j] -= give;
        }
        s.transactions.push_back(t);
    }

    // Step 3: decide what each transaction is waiting for
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < m; j++) {
            int maxAsk = s.total[j] - s.transactions[i].allocation[j];
            maxAsk = min(maxAsk, 2);                // ask for at most 2
            s.transactions[i].request[j] = rand() % (maxAsk + 1);
        }
    }
    return s;
}
