



#include "httplib.h"
#include <sqlite3.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <deque>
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
typedef vector<vector<string>> Rows;

const int STEP_MS = 1800;                 // pause between steps so you can watch a transfer
void sleepMs(int ms) { this_thread::sleep_for(milliseconds(ms)); }

// ====================== 1. Helpers ======================
mutex logMutex;
deque<string> logLines;                   // newest first, shown on the admin page
void say(const string& s) {
    time_t t = time(nullptr);
    char buf[16];
    strftime(buf, sizeof buf, "%H:%M:%S", localtime(&t));
    string line = string(buf) + "  " + s;
    lock_guard<mutex> g(logMutex);
    cout << line << endl;
    logLines.push_front(line);
    if (logLines.size() > 60) logLines.pop_back();
}

// Put a string in quotes for JSON (escape quotes and backslashes).
string js(const string& s) {
    string o = "\"";
    for (char c : s) {
        if (c == '"') o += "\\\"";
        else if (c == '\\') o += "\\\\";
        else if ((unsigned char)c < 32) o += ' ';
        else o += c;
    }
    return o + "\"";
}

// ====================== 2. Database (SQLite) ======================
sqlite3* db = nullptr;
mutex dbMutex;                            // only one thread talks to SQLite at a time

// Run one SQL command. "?" marks are filled from args (safe against SQL injection).
Rows qNoLock(const string& sql, const vector<string>& args = {}) {
    Rows rows;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        say("SQL error: " + string(sqlite3_errmsg(db)));
        return rows;
    }
    for (size_t i = 0; i < args.size(); i++)
        sqlite3_bind_text(st, (int)i + 1, args[i].c_str(), -1, SQLITE_TRANSIENT);
    int n = sqlite3_column_count(st);
    while (sqlite3_step(st) == SQLITE_ROW) {
        vector<string> r;
        for (int c = 0; c < n; c++) {
            const unsigned char* t = sqlite3_column_text(st, c);
            r.push_back(t ? (const char*)t : "");
        }
        rows.push_back(r);
    }
    sqlite3_finalize(st);
    return rows;
}
Rows q(const string& sql, const vector<string>& args = {}) {
    lock_guard<mutex> g(dbMutex);
    return qNoLock(sql, args);
}

void initDatabase() {
    sqlite3_open("bank.db", &db);
    q("CREATE TABLE IF NOT EXISTS users(username TEXT PRIMARY KEY, pin TEXT, role TEXT, name TEXT, acct TEXT)");
    q("CREATE TABLE IF NOT EXISTS accounts(acct TEXT PRIMARY KEY, balance INTEGER)");
    q("CREATE TABLE IF NOT EXISTS txns(id INTEGER PRIMARY KEY, from_acct TEXT, to_acct TEXT, amount INTEGER, status TEXT)");
    if (q("SELECT COUNT(*) FROM users")[0][0] == "0") {           // first run: add demo data
        const char* u[4][3] = {{"kamal", "Kamal Kabdwal", "1001"}, {"ayush", "Ayush", "1002"},
                               {"lakshit", "Lakshit", "1003"}, {"uttkarsh", "Uttkarsh", "1004"}};
        const char* money[4] = {"5000", "3000", "7000", "2000"};
        for (int i = 0; i < 4; i++) {
            q("INSERT INTO users VALUES(?,?,?,?,?)", {u[i][0], "1234", "customer", u[i][1], u[i][2]});
            q("INSERT INTO accounts VALUES(?,?)", {u[i][2], money[i]});
        }
        q("INSERT INTO users VALUES('admin','9999','admin','Admin','')");
        say("Created bank.db with demo users");
    }
    q("UPDATE txns SET status='failed' WHERE status='active'");   // unfinished work from a crash
}
int balanceOf(const string& acct) {
    Rows r = q("SELECT balance FROM accounts WHERE acct=?", {acct});
    return r.empty() ? 0 : stoi(r[0][0]);
}
string nameOf(const string& acct) {
    Rows r = q("SELECT name FROM users WHERE acct=?", {acct});
    return r.empty() ? acct : r[0][0].substr(0, r[0][0].find(' '));
}
// Commit = move the money and mark the transaction done, all or nothing.
void commitTransfer(int txn, const string& from, const string& to, int amt) {
    lock_guard<mutex> g(dbMutex);
    qNoLock("BEGIN");
    qNoLock("UPDATE accounts SET balance=balance-? WHERE acct=?", {to_string(amt), from});
    qNoLock("UPDATE accounts SET balance=balance+? WHERE acct=?", {to_string(amt), to});
    qNoLock("UPDATE txns SET status='done' WHERE id=?", {to_string(txn)});
    qNoLock("COMMIT");
}

// ====================== 3. Login (tokens + roles) ======================
mutex tokMutex;
map<string, string> tokens;               // token -> username
string newToken(const string& user) {
    static mt19937_64 rng{random_device{}()};
    char buf[40];
    lock_guard<mutex> g(tokMutex);
    snprintf(buf, sizeof buf, "%016llx%016llx", (unsigned long long)rng(), (unsigned long long)rng());
    tokens[buf] = user;
    return buf;
}
struct Who { string user, role, name, acct; };
void sendError(httplib::Response& res, int code, const string& msg) {
    res.status = code;
    res.set_content("{\"error\":" + js(msg) + "}", "application/json");
}
// Check the token. "need" = "customer" or "admin" (the server enforces the role).
bool authenticate(const httplib::Request& req, httplib::Response& res, Who& w, const string& need) {
    string tok = req.get_header_value("X-Token"), user;
    {
        lock_guard<mutex> g(tokMutex);
        auto it = tokens.find(tok);
        if (it != tokens.end()) user = it->second;
    }
    Rows r;
    if (!user.empty()) r = q("SELECT role,name,acct FROM users WHERE username=?", {user});
    if (r.empty()) { sendError(res, 401, "Please sign in again"); return false; }
    w = {user, r[0][0], r[0][1], r[0][2]};
    if (w.role != need) { sendError(res, 403, "Not allowed for your role"); return false; }
    return true;
}

// ====================== 4. Lock manager (the deadlock logic) ======================
enum Mode { DETECT = 0, AVOID = 1, NONE = 2 };

class LockManager {
public:
    atomic<int> mode{DETECT};
    struct Snap { map<int, int> owner, waitingFor; vector<int> cycle; };

    // Ask for the lock on one account. true = got it, false = must abort.
    bool lockAccount(int txn, int acct) {
        unique_lock<mutex> lk(m);
        bool announced = false;
        while (true) {
            if (victims.count(txn)) { waitingFor.erase(txn); return false; }  // chosen as victim
            auto it = owner.find(acct);
            if (it == owner.end() || it->second == txn) {                       // free: take it
                owner[acct] = txn;
                waitingFor.erase(txn);
                return true;
            }
            // Wait-Die: older (smaller id) may wait, younger dies.
            if (mode == AVOID && txn > it->second) { waitingFor.erase(txn); return false; }
            waitingFor[txn] = acct;
            if (!announced) {
                say("T" + to_string(txn) + " waits for account " + to_string(acct) +
                    " held by T" + to_string(it->second));
                announced = true;
            }
            cv.wait_for(lk, milliseconds(200));
        }
    }
    void unlockAll(int txn) {
        lock_guard<mutex> lk(m);
        for (auto it = owner.begin(); it != owner.end();) {
            if (it->second == txn) it = owner.erase(it); else ++it;
        }
        waitingFor.erase(txn);
        victims.erase(txn);
        cv.notify_all();
    }
    void detectDeadlock() {               // called by the detector thread
        lock_guard<mutex> lk(m);
        vector<int> cycle = findCycle();
        if (cycle.empty()) return;
        for (int t : cycle) if (victims.count(t)) return;     // already being handled
        string text;
        for (int t : cycle) text += "T" + to_string(t) + " -> ";
        text += "T" + to_string(cycle[0]);
        int victim = *max_element(cycle.begin(), cycle.end()); // youngest = least work done
        victims.insert(victim);
        say("DEADLOCK found: " + text + "  victim = T" + to_string(victim));
        cv.notify_all();
    }
    Snap snapshot() {                     // a copy of the tables, for the admin page
        lock_guard<mutex> lk(m);
        return {owner, waitingFor, findCycle()};
    }
private:
    mutex m;
    condition_variable cv;
    map<int, int> owner;                  // account -> transaction holding the lock
    map<int, int> waitingFor;             // transaction -> account it waits for
    set<int> victims;

    // Wait-For Graph: A -> B means "A waits for a lock that B holds".
    // Each transaction waits for at most one account, so we just follow the chain.
    vector<int> findCycle() {
        for (auto& w : waitingFor) {
            vector<int> path;
            int cur = w.first;
            while (true) {
                auto pos = find(path.begin(), path.end(), cur);
                if (pos != path.end()) return vector<int>(pos, path.end());   // CYCLE
                path.push_back(cur);
                auto wf = waitingFor.find(cur);
                if (wf == waitingFor.end()) break;
                auto ow = owner.find(wf->second);
                if (ow == owner.end() || ow->second == cur) break;
                cur = ow->second;
            }
        }
        return {};
    }
};
LockManager lm;

// ====================== 5. The money transfer (a transaction) ======================
atomic<int> nextTxn{1};                   // id = timestamp, smaller id = older

void runTransfer(int txn, string from, string to, int amt) {
    string tag = "T" + to_string(txn) + " (" + nameOf(from) + " -> " + nameOf(to) +
                 ", Rs " + to_string(amt) + ")";
    int a = stoi(from), b = stoi(to);
    while (true) {                        // an aborted transaction retries
        say(tag + " BEGIN");
        bool committed = false;
        if (lm.lockAccount(txn, a)) {
            if (balanceOf(from) < amt) {
                lm.unlockAll(txn);
                q("UPDATE txns SET status='failed' WHERE id=?", {to_string(txn)});
                say(tag + " FAILED: not enough balance");
                return;
            }
            sleepMs(STEP_MS);             // pretend the database is busy
            if (lm.lockAccount(txn, b)) committed = true;
        }
        if (committed) {
            commitTransfer(txn, from, to, amt);
            lm.unlockAll(txn);
            say(tag + " COMMITTED");
            return;
        }
        // Rollback: nothing was written to the database yet, so just release the locks.
        lm.unlockAll(txn);
        say(tag + " ROLLED BACK, will retry");
        static thread_local mt19937 rng{random_device{}()};
        sleepMs(300 + rng() % 500);
    }
}
int startTransfer(const string& from, const string& to, int amt) {
    int id = nextTxn++;
    q("INSERT INTO txns VALUES(?,?,?,?,'active')", {to_string(id), from, to, to_string(amt)});
    thread(runTransfer, id, from, to, amt).detach();
    return id;
}

// ====================== 6. Web API + main ======================
string statusOf(const string& s, int id, const LockManager::Snap& snap) {
    if (s != "active") return s;          // done or failed
    return snap.waitingFor.count(id) ? "waiting" : "processing";
}
string txnsJson(const string& where, const vector<string>& args, const LockManager::Snap& snap) {
    Rows r = q("SELECT t.id,t.from_acct,t.to_acct,t.amount,t.status,uf.name,ut.name FROM txns t "
               "JOIN users uf ON uf.acct=t.from_acct JOIN users ut ON ut.acct=t.to_acct " + where +
               " ORDER BY t.id DESC LIMIT 40", args);
    string o = "[";
    for (size_t i = 0; i < r.size(); i++) {
        if (i) o += ",";
        o += "{\"id\":" + r[i][0] + ",\"from\":" + js(r[i][1]) + ",\"to\":" + js(r[i][2]) +
             ",\"amount\":" + r[i][3] + ",\"status\":" + js(statusOf(r[i][4], stoi(r[i][0]), snap)) +
             ",\"fromName\":" + js(r[i][5]) + ",\"toName\":" + js(r[i][6]) + "}";
    }
    return o + "]";
}

int main() {
    initDatabase();
    Rows mx = q("SELECT COALESCE(MAX(id),0) FROM txns");
    nextTxn = stoi(mx[0][0]) + 1;

    thread([] {                           // deadlock detector: checks every 0.5 seconds
        while (true) {
            sleepMs(500);
            if (lm.mode == DETECT) lm.detectDeadlock();
        }
    }).detach();

    httplib::Server svr;
    using httplib::Request; using httplib::Response;
    auto json = [](Response& res, const string& body) { res.set_content(body, "application/json"); };

    svr.Post("/api/login", [&](const Request& req, Response& res) {
        string user = req.get_param_value("username"), pin = req.get_param_value("pin");
        string want = req.get_param_value("role") == "admin" ? "admin" : "customer";
        Rows r = q("SELECT role,name,acct FROM users WHERE username=? AND pin=? AND role=?", {user, pin, want});
        if (r.empty()) { sendError(res, 401, "Wrong username or PIN"); return; }
        say("LOGIN " + user + " (" + want + ")");
        json(res, "{\"token\":" + js(newToken(user)) + ",\"username\":" + js(user) +
                  ",\"role\":" + js(r[0][0]) + ",\"name\":" + js(r[0][1]) + "}");
    });

    svr.Get("/api/me", [&](const Request& req, Response& res) {
        Who w;
        if (!authenticate(req, res, w, "customer")) return;
        auto snap = lm.snapshot();
        string others = "[";
        Rows o = q("SELECT acct,name FROM users WHERE role='customer' AND acct<>? ORDER BY acct", {w.acct});
        for (size_t i = 0; i < o.size(); i++)
            others += string(i ? "," : "") + "{\"acct\":" + js(o[i][0]) + ",\"name\":" + js(o[i][1]) + "}";
        json(res, "{\"name\":" + js(w.name) + ",\"acct\":" + js(w.acct) + ",\"balance\":" +
                  to_string(balanceOf(w.acct)) + ",\"others\":" + others + "],\"txns\":" +
                  txnsJson("WHERE t.from_acct=? OR t.to_acct=?", {w.acct, w.acct}, snap) + "}");
    });

    svr.Post("/api/transfer", [&](const Request& req, Response& res) {
        Who w;
        if (!authenticate(req, res, w, "customer")) return;
        string to = req.get_param_value("to");
        int amt = atoi(req.get_param_value("amount").c_str());
        if (amt < 1) { sendError(res, 400, "Enter an amount of at least 1"); return; }
        if (to == w.acct || q("SELECT 1 FROM users WHERE acct=? AND role='customer'", {to}).empty()) {
            sendError(res, 400, "Choose a valid receiver"); return;
        }
        if (balanceOf(w.acct) < amt) { sendError(res, 400, "Not enough balance for this transfer"); return; }
        int id = startTransfer(w.acct, to, amt);
        json(res, "{\"id\":" + to_string(id) + "}");
    });

    svr.Get("/api/admin", [&](const Request& req, Response& res) {
        Who w;
        if (!authenticate(req, res, w, "admin")) return;
        auto snap = lm.snapshot();
        string locks = "[", edges = "[", accts = "[", logs = "[";
        Rows a = q("SELECT u.acct,u.name,a.balance FROM users u JOIN accounts a ON a.acct=u.acct ORDER BY u.acct");
        for (size_t i = 0; i < a.size(); i++) {
            int acct = stoi(a[i][0]);
            string waiting = "[";
            bool first = true;
            for (auto& wf : snap.waitingFor)
                if (wf.second == acct) { waiting += (first ? "" : ",") + to_string(wf.first); first = false; }
            auto ow = snap.owner.find(acct);
            locks += string(i ? "," : "") + "{\"acct\":" + js(a[i][0]) + ",\"name\":" + js(a[i][1]) +
                     ",\"owner\":" + (ow == snap.owner.end() ? "0" : to_string(ow->second)) +
                     ",\"waiting\":" + waiting + "]}";
            accts += string(i ? "," : "") + "{\"acct\":" + js(a[i][0]) + ",\"name\":" + js(a[i][1]) +
                     ",\"balance\":" + a[i][2] + "}";
        }
        bool firstEdge = true;
        for (auto& wf : snap.waitingFor) {
            auto ow = snap.owner.find(wf.second);
            if (ow != snap.owner.end() && ow->second != wf.first) {
                edges += string(firstEdge ? "" : ",") + "[" + to_string(wf.first) + "," + to_string(ow->second) + "]";
                firstEdge = false;
            }
        }
        {
            lock_guard<mutex> g(logMutex);
            for (size_t i = 0; i < logLines.size(); i++) logs += string(i ? "," : "") + js(logLines[i]);
        }
        const char* modeName[3] = {"detect", "waitdie", "none"};
        json(res, "{\"mode\":" + js(modeName[lm.mode]) + ",\"locks\":" + locks + "],\"edges\":" + edges +
                  "],\"cycle\":" + (snap.cycle.empty() ? "false" : "true") + ",\"accounts\":" + accts +
                  "],\"txns\":" + txnsJson("", {}, snap) + ",\"log\":" + logs + "]}");
    });

    svr.Post("/api/admin/mode", [&](const Request& req, Response& res) {
        Who w;
        if (!authenticate(req, res, w, "admin")) return;
        string m = req.get_param_value("mode");
        lm.mode = (m == "waitdie") ? AVOID : (m == "none") ? NONE : DETECT;
        say("ADMIN changed mode to " + m);
        json(res, "{\"ok\":true}");
    });

    svr.Post("/api/admin/demo", [&](const Request& req, Response& res) {
        Who w;
        if (!authenticate(req, res, w, "admin")) return;
        say("ADMIN started deadlock demo: Kamal <-> Ayush");
        startTransfer("1001", "1002", 100);
        startTransfer("1002", "1001", 200);
        json(res, "{\"ok\":true}");
    });

    svr.set_mount_point("/", "./ui");     // the web page files
    cout << "Hill Bank is running: open http://localhost:8080\n";
    svr.listen("0.0.0.0", 8080);
}