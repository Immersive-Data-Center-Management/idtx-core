// Copyright 2026 SAP SE or an SAP affiliate company and idtx-core contributors.
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <nlohmann/json.hpp>

namespace idtx::session {
// Bounded results are independent of Save/publish. A high-water mark prevents
// evicted requests from becoming new mutations. Request ids increase per member.
class OperationEvidence {
public:
    enum class Status { New, Replay, Expired, Reused, Invalid };
    struct Result { Status status; std::vector<std::string> frames; };
    template<class IsLive> void PruneWatermarks(IsLive live) {
        std::lock_guard lock(mutex_);
        if(high_water_.size()<4096) return;
        // Expired memberships can never bind again. Their retained receipts
        // remain queryable, while long-lived workspaces can admit new writers.
        std::erase_if(high_water_,[&](const auto& value){return !live(value.first);});
    }
    Result Begin(const std::string& member, std::uint64_t id, const std::string& fingerprint, const std::string& principal = {}) {
        std::lock_guard lock(mutex_);
        if (!id || member.empty()) return {Status::Invalid, {}};
        if (fingerprint.size() > 1024 * 1024 || (!high_water_.contains(member) && high_water_.size() >= 4096))
            return {Status::Invalid, {}};
        const auto key = member + ":" + std::to_string(id);
        if (auto it = entries_.find(key); it != entries_.end())
            return {it->second.fingerprint == fingerprint ? Status::Replay : Status::Reused, it->second.frames};
        if (id <= high_water_[member]) return {Status::Expired, {}};
        high_water_[member] = id;
        while (order_.size() >= 1024 || total_bytes_ + fingerprint.size() > MaxBytes) Evict();
        order_.push_back(key);
        entries_[key].fingerprint = fingerprint;
        entries_[key].principal = principal;
        total_bytes_ += fingerprint.size();
        return {Status::New, {}};
    }
    void Record(const std::string& member, std::uint64_t id, const std::string& frame, bool terminal = false) {
        std::lock_guard lock(mutex_);
        auto it = entries_.find(member + ":" + std::to_string(id));
        if (it == entries_.end() || it->second.complete) return;
        if (it->second.frames.size() < 64 && it->second.bytes + frame.size() <= 1024 * 1024
            && total_bytes_ + frame.size() <= MaxBytes) {
            it->second.frames.push_back(frame); it->second.bytes += frame.size();
            total_bytes_ += frame.size();
            it->second.complete = terminal;
        }
    }
    nlohmann::json Snapshot() const {
        std::lock_guard lock(mutex_);
        nlohmann::json records = nlohmann::json::array();
        for (const auto& key : order_) {
            const auto& e = entries_.at(key);
            nlohmann::json frames = nlohmann::json::array();
            for (const auto& frame : e.frames) frames.push_back(Bytes(frame));
            records.push_back({{"key",key},{"principal",e.principal},{"fingerprint",Bytes(e.fingerprint)},
                               {"frames",frames},{"complete",e.complete}});
        }
        return {{"high_water",high_water_},{"records",records}};
    }
    void Restore(const nlohmann::json& snapshot) {
        std::lock_guard lock(mutex_);
        entries_.clear(); order_.clear(); total_bytes_=0;
        high_water_=snapshot.value("high_water",decltype(high_water_){});
        if(high_water_.size()>4096) throw std::invalid_argument("invalid receipt high water");
        for(const auto& record:snapshot.value("records",nlohmann::json::array())) {
            if(order_.size()>=1024) throw std::invalid_argument("too many receipts");
            Entry e;
            e.principal=record.at("principal").get<std::string>();
            e.fingerprint=String(record.at("fingerprint"));
            for(const auto& frame:record.at("frames")) {
                e.frames.push_back(String(frame)); e.bytes+=e.frames.back().size();
            }
            total_bytes_+=e.bytes+e.fingerprint.size();
            if(total_bytes_>MaxBytes || e.frames.size()>64) throw std::invalid_argument("receipt budget exceeded");
            e.complete=record.value("complete",false);
            auto key=record.at("key").get<std::string>();
            order_.push_back(key); entries_[key]=std::move(e);
        }
    }
    nlohmann::json Lookup(const std::string& principal, const std::string& member, std::uint64_t id) const {
        std::lock_guard lock(mutex_);
        auto it=entries_.find(member+":"+std::to_string(id));
        if(it==entries_.end() || it->second.principal!=principal) return nullptr;
        nlohmann::json frames=nlohmann::json::array();
        for(const auto& frame:it->second.frames) frames.push_back(Bytes(frame));
        return {{"membership_id",member},{"request_id",id},{"status",it->second.complete?"complete":"indeterminate"},
                {"encoding","protobuf_bytes"},{"frames",frames}};
    }
private:
    static constexpr std::size_t MaxBytes=4*1024*1024;
    static std::vector<std::uint8_t> Bytes(const std::string& value) { return {value.begin(),value.end()}; }
    static std::string String(const nlohmann::json& value) {
        auto bytes=value.get<std::vector<std::uint8_t>>(); return {bytes.begin(),bytes.end()};
    }
    void Evict() {
        const auto& entry=entries_.at(order_.front()); total_bytes_-=entry.bytes+entry.fingerprint.size();
        entries_.erase(order_.front()); order_.pop_front();
    }
    struct Entry { std::string fingerprint, principal; std::vector<std::string> frames; std::size_t bytes = 0; bool complete = false; };
    mutable std::mutex mutex_;
    std::unordered_map<std::string, std::uint64_t> high_water_;
    std::unordered_map<std::string, Entry> entries_;
    std::deque<std::string> order_;
    std::size_t total_bytes_ = 0;
};
}
