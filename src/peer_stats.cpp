#include "peer_stats.hpp"

#include <libtorrent/time.hpp>

#include <algorithm>

namespace lt = libtorrent;

namespace btclient {

namespace {

constexpr double kIncomingRequestBurstGapMs = 100.0;

json optional_double(std::optional<double> const& value)
{
    if (!value.has_value()) return nullptr;
    return *value;
}

json optional_string(std::string const& value)
{
    if (value.empty()) return nullptr;
    return value;
}

std::int64_t connected_duration_ns(PeerStats const& peer)
{
    std::int64_t const start = peer.connected_mono_ns != 0 ? peer.connected_mono_ns : peer.first_seen_mono_ns;
    std::int64_t const end = peer.disconnected_mono_ns != 0 ? peer.disconnected_mono_ns : peer.last_seen_mono_ns;
    if (start == 0 || end <= start) return 0;
    return end - start;
}

bool peer_has_recent_activity(
    lt::peer_info const& peer,
    double download_rate,
    double upload_rate,
    std::int64_t snapshot_interval_ms)
{
    return download_rate > 0.0
        || upload_rate > 0.0
        || peer.download_queue_length > 0
        || peer.upload_queue_length > 0
        || lt::total_milliseconds(peer.last_active) <= snapshot_interval_ms * 2;
}

bool state_implies_network_piece_completion(lt::torrent_status::state_t state)
{
    using state_t = lt::torrent_status::state_t;
    switch (state)
    {
        case state_t::downloading:
        case state_t::finished:
        case state_t::seeding:
            return true;
        default:
            return false;
    }
}

}  // namespace

PeerStats::PeerStats(
    std::string peer_key_value,
    std::string endpoint_key_value,
    std::string peer_ip_value,
    int peer_port_value,
    TimestampPair const& ts,
    std::string direction_value,
    std::string transport_value)
    : peer_key(std::move(peer_key_value))
    , endpoint_key(std::move(endpoint_key_value))
    , peer_ip(std::move(peer_ip_value))
    , peer_port(peer_port_value)
    , direction(std::move(direction_value))
    , transport(std::move(transport_value))
    , first_seen_utc(ts.utc_ts)
    , last_seen_utc(ts.utc_ts)
    , connected_utc(ts.utc_ts)
    , first_seen_mono_ns(ts.mono_ns)
    , last_seen_mono_ns(ts.mono_ns)
    , connected_mono_ns(ts.mono_ns)
    , last_activity_window_mono_ns(ts.mono_ns)
{
}

EventPeerContext PeerStats::event_context() const
{
    EventPeerContext context;
    context.peer_key = peer_key;
    context.peer_ip = peer_ip;
    context.peer_port = peer_port;
    context.direction = direction;
    context.transport = transport;
    return context;
}

void PeerStats::mark_seen(TimestampPair const& ts)
{
    if (first_seen_mono_ns == 0)
    {
        first_seen_mono_ns = ts.mono_ns;
        first_seen_utc = ts.utc_ts;
    }

    last_seen_mono_ns = ts.mono_ns;
    last_seen_utc = ts.utc_ts;
}

void PeerStats::note_connect(
    TimestampPair const& ts,
    std::string const& direction_value,
    std::string const& transport_value,
    bool from_connect_alert)
{
    mark_seen(ts);

    // Snapshot data can arrive before the explicit connect alert. Keep early
    // guesses only until the alert gives us the authoritative direction/socket.
    if (!from_connect_alert || !saw_connect_alert)
    {
        if (!direction_value.empty() && direction == "unknown") direction = direction_value;
        if (!transport_value.empty() && transport == "unknown") transport = transport_value;
    }

    active_connection = true;
    if (connected_mono_ns == 0)
    {
        connected_mono_ns = ts.mono_ns;
        connected_utc = ts.utc_ts;
    }

    if (!last_activity_window_mono_ns.has_value())
    {
        last_activity_window_mono_ns = ts.mono_ns;
    }

    if (from_connect_alert)
    {
        saw_connect_alert = true;
        direction = direction_value;
        transport = transport_value;
    }
}

void PeerStats::note_disconnect(TimestampPair const& ts)
{
    mark_seen(ts);
    flush_incoming_request_burst();
    advance_activity_window(ts.mono_ns, false);
    disconnected_mono_ns = ts.mono_ns;
    disconnected_utc = ts.utc_ts;
    active_connection = false;
}

void PeerStats::note_request_sent(TimestampPair const& ts)
{
    mark_seen(ts);
}

void PeerStats::note_block_response(TimestampPair const& ts)
{
    mark_seen(ts);
}

void PeerStats::note_timeout(TimestampPair const& ts)
{
    mark_seen(ts);
}

void PeerStats::note_drop(TimestampPair const& ts)
{
    mark_seen(ts);
}

void PeerStats::note_incoming_request(TimestampPair const& ts)
{
    mark_seen(ts);
    ++incoming_requests_received;

    if (last_incoming_request_mono_ns.has_value())
    {
        incoming_request_gap_ms_samples.push_back(
            ns_to_ms(ts.mono_ns - *last_incoming_request_mono_ns));
    }

    last_incoming_request_mono_ns = ts.mono_ns;
    note_incoming_request_burst(ts.mono_ns);
}

void PeerStats::note_block_uploaded(TimestampPair const& ts)
{
    mark_seen(ts);
    ++blocks_uploaded;
}

void PeerStats::update_from_snapshot(
    lt::peer_info const& peer,
    TimestampPair const& ts,
    std::int64_t snapshot_interval_ms)
{
    mark_seen(ts);

    if (direction == "unknown")
    {
        if (has_flag(peer.flags, lt::peer_info::outgoing_connection))
        {
            direction = "outbound";
        }
        else if (has_flag(peer.source, lt::peer_info::incoming))
        {
            direction = "inbound";
        }
    }
    if (transport == "unknown")
    {
        transport = transport_from_peer_info(peer);
    }

    total_download_bytes = peer.total_download;
    total_upload_bytes = peer.total_upload;

    double const download_rate = peer.payload_down_speed > 0
        ? static_cast<double>(peer.payload_down_speed)
        : static_cast<double>(peer.down_speed);
    double const upload_rate = peer.payload_up_speed > 0
        ? static_cast<double>(peer.payload_up_speed)
        : static_cast<double>(peer.up_speed);

    bool const active_now = peer_has_recent_activity(
        peer,
        download_rate,
        upload_rate,
        snapshot_interval_ms);

    advance_activity_window(ts.mono_ns, active_now);
}

void PeerStats::finalize(TimestampPair const& session_end)
{
    flush_incoming_request_burst();
    if (active_connection)
    {
        note_disconnect(session_end);
    }
    else if (last_activity_window_mono_ns.has_value())
    {
        advance_activity_window(session_end.mono_ns, false);
    }
}

json PeerStats::to_json() const
{
    DistributionSummary const incoming_request_gap_summary =
        summarize_samples(incoming_request_gap_ms_samples);
    DistributionSummary const incoming_request_burst_size_summary =
        summarize_samples(incoming_request_burst_size_samples);
    DistributionSummary const incoming_request_burst_duration_summary =
        summarize_samples(incoming_request_burst_duration_ms_samples);
    DistributionSummary const incoming_request_burst_idle_gap_summary =
        summarize_samples(incoming_request_burst_idle_gap_ms_samples);

    return {
        {"peer_key", peer_key},
        {"peer_ip", peer_ip},
        {"peer_port", peer_port},
        {"direction", direction},
        {"transport", transport},
        {"first_seen_utc", optional_string(first_seen_utc)},
        {"last_seen_utc", optional_string(last_seen_utc)},
        {"connected_utc", optional_string(connected_utc)},
        {"disconnected_utc", optional_string(disconnected_utc)},
        {"connection_duration_ms", ns_to_ms(connected_duration_ns(*this))},
        {"mean_incoming_request_burst_size", optional_double(incoming_request_burst_size_summary.mean)},
        {"p95_incoming_request_burst_size", optional_double(incoming_request_burst_size_summary.p95)},
        {"mean_incoming_request_burst_duration_ms", optional_double(incoming_request_burst_duration_summary.mean)},
        {"p95_incoming_request_burst_duration_ms", optional_double(incoming_request_burst_duration_summary.p95)},
        {"mean_incoming_request_burst_idle_gap_ms", optional_double(incoming_request_burst_idle_gap_summary.mean)},
        {"p95_incoming_request_burst_idle_gap_ms", optional_double(incoming_request_burst_idle_gap_summary.p95)},
        {"active_time_ms", ns_to_ms(active_time_ns)},
        {"total_upload_bytes", total_upload_bytes},
        {"incoming_requests_received", incoming_requests_received},
        {"blocks_uploaded", blocks_uploaded},
        {"mean_incoming_request_gap_ms", optional_double(incoming_request_gap_summary.mean)},
        {"p50_incoming_request_gap_ms", optional_double(incoming_request_gap_summary.p50)},
        {"p95_incoming_request_gap_ms", optional_double(incoming_request_gap_summary.p95)},
    };
}

void PeerStats::note_incoming_request_burst(std::int64_t mono_ns)
{
    if (!incoming_request_burst_active)
    {
        incoming_request_burst_active = true;
        current_incoming_request_burst_size = 1;
        current_incoming_request_burst_start_mono_ns = mono_ns;
        current_incoming_request_burst_last_mono_ns = mono_ns;
        return;
    }

    double const gap_ms = ns_to_ms(mono_ns - current_incoming_request_burst_last_mono_ns);
    if (gap_ms <= kIncomingRequestBurstGapMs)
    {
        ++current_incoming_request_burst_size;
        current_incoming_request_burst_last_mono_ns = mono_ns;
        return;
    }

    flush_incoming_request_burst();
    incoming_request_burst_idle_gap_ms_samples.push_back(gap_ms);
    incoming_request_burst_active = true;
    current_incoming_request_burst_size = 1;
    current_incoming_request_burst_start_mono_ns = mono_ns;
    current_incoming_request_burst_last_mono_ns = mono_ns;
}

void PeerStats::flush_incoming_request_burst()
{
    if (!incoming_request_burst_active) return;

    incoming_request_burst_size_samples.push_back(
        static_cast<double>(current_incoming_request_burst_size));
    incoming_request_burst_duration_ms_samples.push_back(ns_to_ms(
        current_incoming_request_burst_last_mono_ns
            - current_incoming_request_burst_start_mono_ns));

    incoming_request_burst_active = false;
    current_incoming_request_burst_size = 0;
    current_incoming_request_burst_start_mono_ns = 0;
    current_incoming_request_burst_last_mono_ns = 0;
}

void PeerStats::advance_activity_window(std::int64_t mono_ns, bool active_now)
{
    if (last_activity_window_mono_ns.has_value() && mono_ns > *last_activity_window_mono_ns)
    {
        std::int64_t const delta = mono_ns - *last_activity_window_mono_ns;
        if (last_activity_window_active)
        {
            active_time_ns += delta;
        }
    }

    last_activity_window_mono_ns = mono_ns;
    last_activity_window_active = active_now;
}

SessionStats::SessionStats(
    std::string run_id_value,
    std::string session_id_value,
    TimestampPair const& start)
    : run_id(std::move(run_id_value))
    , session_id(std::move(session_id_value))
    , started_utc(start.utc_ts)
    , start_mono_ns(start.mono_ns)
{
}

PeerStats& SessionStats::ensure_peer_for_endpoint(
    lt::tcp::endpoint const& endpoint,
    TimestampPair const& ts,
    std::string direction,
    std::string transport)
{
    std::string const endpoint_key = endpoint_to_string(endpoint);
    unique_peer_endpoints.insert(endpoint_key);

    auto const active_it = active_peer_key_by_endpoint.find(endpoint_key);
    if (active_it != active_peer_key_by_endpoint.end())
    {
        return peers_by_key.at(active_it->second);
    }

    int const sequence = ++connect_sequence_by_endpoint[endpoint_key];
    std::string const peer_key = endpoint_key + "#" + std::to_string(sequence);

    // A peer may reconnect from the same endpoint. The sequence suffix keeps
    // each connection record distinct while preserving the endpoint identity.
    PeerStats peer(
        peer_key,
        endpoint_key,
        endpoint.address().to_string(),
        endpoint.port(),
        ts,
        std::move(direction),
        std::move(transport));
    auto result = peers_by_key.emplace(peer_key, std::move(peer));
    active_peer_key_by_endpoint[endpoint_key] = peer_key;
    return result.first->second;
}

PeerStats& SessionStats::note_peer_connect(
    lt::tcp::endpoint const& endpoint,
    TimestampPair const& ts,
    std::string const& direction,
    std::string const& transport)
{
    PeerStats& peer = ensure_peer_for_endpoint(endpoint, ts, direction, transport);
    if (!peer.saw_connect_alert)
    {
        ++successful_peer_connects;
    }
    peer.note_connect(ts, direction, transport, true);
    return peer;
}

PeerStats& SessionStats::note_peer_event(
    lt::tcp::endpoint const& endpoint,
    TimestampPair const& ts,
    std::string direction,
    std::string transport)
{
    PeerStats& peer = ensure_peer_for_endpoint(endpoint, ts, std::move(direction), std::move(transport));
    peer.mark_seen(ts);
    return peer;
}

PeerStats* SessionStats::note_peer_disconnect(
    lt::tcp::endpoint const& endpoint,
    TimestampPair const& ts)
{
    PeerStats& peer = note_peer_event(endpoint, ts);
    peer.note_disconnect(ts);
    active_peer_key_by_endpoint.erase(peer.endpoint_key);
    ++disconnect_count;
    return &peer;
}

PeerStats& SessionStats::note_peer_snapshot(
    lt::peer_info const& peer,
    TimestampPair const& ts,
    std::int64_t snapshot_interval_ms)
{
    std::string direction = "unknown";
    if (has_flag(peer.flags, lt::peer_info::outgoing_connection))
    {
        direction = "outbound";
    }
    else if (has_flag(peer.source, lt::peer_info::incoming))
    {
        direction = "inbound";
    }

    PeerStats& stats = ensure_peer_for_endpoint(
        peer.ip,
        ts,
        direction,
        transport_from_peer_info(peer));
    stats.update_from_snapshot(peer, ts, snapshot_interval_ms);
    return stats;
}

void SessionStats::note_piece_finished()
{
    bool const network_piece = state_implies_network_piece_completion(latest_torrent_state);
    if (!network_piece)
    {
        ++verification_piece_completions;
        return;
    }

    ++piece_completions;
}

void SessionStats::set_initial_totals(lt::torrent_status const& torrent_status)
{
    initial_total_done_bytes = torrent_status.total_done;
    initial_total_upload_bytes = torrent_status.total_upload;
    final_total_done_bytes = torrent_status.total_done;
    final_total_upload_bytes = torrent_status.total_upload;
    total_download_bytes = 0;
    total_upload_bytes = 0;
    latest_torrent_state = torrent_status.state;
}

void SessionStats::note_torrent_state(lt::torrent_status::state_t state)
{
    latest_torrent_state = state;
}

void SessionStats::note_alert_loss(int dropped_alert_type_bits)
{
    alert_loss_detected = true;
    ++alerts_dropped_notifications;
    alerts_dropped_type_bits_total += dropped_alert_type_bits;
}

void SessionStats::record_session_snapshot(lt::torrent_status const& torrent_status)
{
    latest_torrent_state = torrent_status.state;
    final_total_done_bytes = torrent_status.total_done;
    final_total_upload_bytes = torrent_status.total_upload;
    total_download_bytes = (std::max)(
        std::int64_t{0},
        final_total_done_bytes - initial_total_done_bytes);
    total_upload_bytes = (std::max)(
        std::int64_t{0},
        final_total_upload_bytes - initial_total_upload_bytes);
    session_download_rate_samples.push_back(static_cast<double>(torrent_status.download_rate));
    session_upload_rate_samples.push_back(static_cast<double>(torrent_status.upload_rate));
    max_peers_observed = (std::max)(max_peers_observed, torrent_status.num_peers);
    max_seeds_observed = (std::max)(max_seeds_observed, torrent_status.num_seeds);
}

void SessionStats::finalize(TimestampPair const& end)
{
    ended_utc = end.utc_ts;
    end_mono_ns = end.mono_ns;

    for (auto& entry : peers_by_key)
    {
        entry.second.finalize(end);
    }
}

std::size_t SessionStats::unique_peers_seen() const
{
    return unique_peer_endpoints.size();
}

json SessionStats::peer_summaries_json() const
{
    json peers = json::array();
    for (auto const& entry : peers_by_key)
    {
        peers.push_back(entry.second.to_json());
    }
    return peers;
}

}  // namespace btclient
