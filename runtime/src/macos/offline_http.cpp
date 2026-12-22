// Offline console model: the client and transaction lifecycle is local. No
// HTTP request leaves the machine, and no response or HTTP status is invented.
#include "hle.h"
#include <map>
#include <mutex>

namespace {
constexpr u32 already = 0x80710001, not_ready = 0x80710002, no_memory = 0x80710003,
    no_buffer = 0x80710004, bad_uri = 0x80710007, bad_method = 0x80710009,
    bad_client = 0x80710010, bad_tx = 0x80710011, not_sent = 0x80710013,
    bad_value = 0x80710027, net_down = 0x80710532;
struct Transaction { u32 client; u64 length = 0; };
std::map<u32,s64> clients; // send timeout in microseconds
std::map<u32,Transaction> transactions;
std::mutex mutex;
u32 next_id = 1;
bool ready = false;
}
HLE(cellHttpInit) {
    std::lock_guard guard(mutex);
    if (ready) RET(already);
    if (!A32(0)) RET(no_buffer);
    if (!A32(1)) RET(no_memory);
    ready = true; RET(OK);
}
HLE(cellHttpEnd) {
    std::lock_guard guard(mutex);
    if (!ready) RET(not_ready);
    transactions.clear(); clients.clear(); ready = false; RET(OK);
}
HLE(cellHttpCreateClient) {
    std::lock_guard guard(mutex);
    if (!ready) RET(not_ready);
    if (!A32(0)) RET(no_buffer);
    const u32 id = next_id++;
    clients.emplace(id,0); st32(P(A32(0)),id); RET(OK);
}
HLE(cellHttpDestroyClient) {
    std::lock_guard guard(mutex);
    if (!ready) RET(not_ready);
    if (!clients.erase(A32(0))) RET(bad_client);
    std::erase_if(transactions,[&](const auto& pair) { return pair.second.client == A32(0); });
    RET(OK);
}
HLE(cellHttpClientSetSendTimeout) {
    std::lock_guard guard(mutex);
    if (!ready) RET(not_ready);
    auto client = clients.find(A32(0));
    if (client == clients.end()) RET(bad_client);
    if (s64(A(1)) < 0) RET(bad_value);
    client->second = s64(A(1)); RET(OK);
}
HLE(cellHttpCreateTransaction) {
    std::lock_guard guard(mutex);
    if (!ready) RET(not_ready);
    if (!clients.contains(A32(1))) RET(bad_client);
    if (!A32(0)) RET(no_buffer);
    if (!A32(2) || !ld8(P(A32(2)))) RET(bad_method);
    if (!A32(3) || !ld32(P(A32(3)+4))) RET(bad_uri);
    const u32 id = next_id++;
    transactions.emplace(id,Transaction{A32(1)}); st32(P(A32(0)),id); RET(OK);
}
HLE(cellHttpDestroyTransaction) {
    std::lock_guard guard(mutex);
    if (!ready) RET(not_ready);
    RET(transactions.erase(A32(0)) ? OK : bad_tx);
}
HLE(cellHttpRequestSetContentLength) {
    std::lock_guard guard(mutex);
    if (!ready) RET(not_ready);
    auto tx = transactions.find(A32(0));
    if (tx == transactions.end()) RET(bad_tx);
    tx->second.length = A(1); RET(OK);
}
static u32 status(u32 id, u32 result) {
    std::lock_guard guard(mutex);
    return !ready ? not_ready : !transactions.contains(id) ? bad_tx : result;
}
HLE(cellHttpSendRequest) {
    if (A32(3)) st32(P(A32(3)),0);
    RET(status(A32(0),net_down));
}
HLE(cellHttpRecvResponse) {
    if (A32(3)) st32(P(A32(3)),0);
    RET(status(A32(0),not_sent));
}
HLE(cellHttpResponseGetStatusCode) { RET(status(A32(0),not_sent)); }
HLE(cellHttpResponseGetContentLength) { RET(status(A32(0),not_sent)); }
