#include "urgent_pieces.hpp"

#include "libtorrent/peer_connection.hpp"
#include "libtorrent/peer_info.hpp"
#include "libtorrent/torrent_info.hpp"

#include <algorithm>
#include <set>

namespace libtorrent_wrapper {

namespace {

constexpr int block_size = 16 * 1024;

// how long a piece is urgent after somebody asked for it
constexpr auto urgent_time = lt::seconds(5);

// how long to wait for a block before another peer is asked; tick() is called
// about once per second
constexpr auto patience = lt::milliseconds(900);

// each additional request can cost a needless download of the block
constexpr std::size_t max_peers_per_block = 4;

// what to expect of a peer that has not sent anything yet, in bytes per second
constexpr int unknown_speed = 20'000;

// A peer that can be asked for urgent blocks.
//
// libtorrent has its own estimate of how long a peer takes, but that one can be
// milliseconds for a peer with thousands of queued requests.
struct Candidate {
  std::shared_ptr<lt::peer_connection> connection;
  int speed; // bytes per second
  int queue; // requests that it answers first

  double wait() const { return double(queue + 1) * block_size / speed; }
};

} // namespace

UrgentPieces::UrgentPieces(lt::torrent_handle torrent) : m_torrent(std::move(torrent)) {}

void UrgentPieces::add(std::vector<lt::piece_index_t> const& pieces) {
  auto const now = lt::clock_type::now();
  std::lock_guard<std::mutex> lock(m_mutex);
  for (auto piece : pieces) {
    m_urgent.try_emplace(piece, Urgency{now, now}).first->second.until = now + urgent_time;
  }
}

std::map<lt::piece_index_t, UrgentPieces::Urgency> UrgentPieces::get_urgent() {
  auto const now = lt::clock_type::now();
  std::lock_guard<std::mutex> lock(m_mutex);
  for (auto i = m_urgent.begin(); i != m_urgent.end();) {
    i = i->second.until < now ? m_urgent.erase(i) : std::next(i);
  }
  return m_urgent;
}

std::shared_ptr<lt::peer_plugin>
UrgentPieces::new_connection(lt::peer_connection_handle const& peer) {
  m_peers.push_back(peer);
  return nullptr;
}

void UrgentPieces::tick() {
  m_peers.erase(std::remove_if(m_peers.begin(), m_peers.end(),
                               [](lt::peer_connection_handle const& peer) {
                                 return !peer.native_handle() || peer.is_disconnecting();
                               }),
                m_peers.end());

  auto const urgent = get_urgent();
  auto const info = urgent.empty() ? nullptr : m_torrent.torrent_file();
  if (info == nullptr) {
    m_requests.clear();
    return;
  }

  // the ones that libtorrent would ask for urgent blocks too
  std::vector<Candidate> peers;
  for (auto const& peer : m_peers) {
    auto connection = peer.native_handle();
    if (connection->can_request_time_critical()) {
      lt::peer_info state;
      peer.get_peer_info(state);
      peers.push_back({std::move(connection), std::max(state.payload_down_speed, unknown_speed),
                       state.download_queue_length});
    }
  }

  auto const now = lt::clock_type::now();
  auto const started = m_torrent.get_download_queue();
  std::map<lt::piece_block, Request> requests;
  std::set<std::shared_ptr<lt::peer_connection>> asked;

  for (auto const& [piece_index, urgency] : urgent) {
    auto const piece = piece_index; // can be captured below
    if (piece < lt::piece_index_t(0) || piece >= info->end_piece() || m_torrent.have_piece(piece)) {
      continue;
    }
    auto const progress =
        std::find_if(started.begin(), started.end(),
                     [&](lt::partial_piece_info const& p) { return p.piece_index == piece; });

    int const blocks = (info->piece_size(piece) + block_size - 1) / block_size;
    for (int index = 0; index < blocks; ++index) {
      lt::piece_block const block(piece, index);
      Request request{now, {}};

      bool const is_requested =
          progress != started.end() && progress->blocks[index].state != lt::block_info::none;
      if (is_requested) {
        lt::block_info const& state = progress->blocks[index];
        if (state.state != lt::block_info::requested) {
          continue; // it has arrived
        }
        auto const known = m_requests.find(block);
        if (known == m_requests.end()) {
          // libtorrent does not tell when it was requested
          request.since = urgency.since;
          request.peers.push_back(state.peer());
        } else {
          request = known->second;
        }
        if (now - request.since < patience || request.peers.size() >= max_peers_per_block
            // libtorrent has already asked somebody else by itself
            || state.num_peers > request.peers.size()) {
          requests.emplace(block, std::move(request));
          continue;
        }
      }

      Candidate* fastest = nullptr;
      for (auto& peer : peers) {
        auto const& connection = peer.connection;
        if ((fastest == nullptr || peer.wait() < fastest->wait()) && connection->has_piece(piece) &&
            connection->can_request_time_critical() &&
            std::find(request.peers.begin(), request.peers.end(), connection->remote()) ==
                request.peers.end()) {
          fastest = &peer;
        }
      }
      if (fastest != nullptr) {
        auto const& connection = fastest->connection;
        auto const flags = lt::peer_connection::time_critical |
                           (is_requested ? lt::peer_connection::busy : lt::request_flags_t{});
        if (connection->add_request(block, flags)) {
          ++fastest->queue;
          asked.insert(connection);
          request.since = now;
        }
        request.peers.push_back(connection->remote());
      }
      if (!request.peers.empty()) {
        requests.emplace(block, std::move(request));
      }
    }
  }

  for (auto const& peer : asked) {
    peer->send_block_requests();
  }
  m_requests = std::move(requests);
}

} // namespace libtorrent_wrapper
