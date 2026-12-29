#include <rlbot/Client.h>

#include "Log.h"
#include "Message.h"
#include "Pool.h"
#include "Socket.h"
#include "TracyHelper.h"

#ifdef _WIN32
#include "WsaData.h"
#elif defined(RLBOT_CPP_USE_IO_URING)
#include <liburing.h>
#else
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <shared_mutex>
#include <thread>

using namespace rlbot;
using namespace rlbot::detail;

namespace
{
/// @brief Socket buffer large enough to hold at least 4 messages
constexpr auto SOCKET_BUFFER_SIZE = 4 * (std::numeric_limits<std::uint16_t>::max () + 1u);

constexpr auto PREALLOCATED_BUFFERS = 32;

constexpr auto COMPLETION_KEY_SOCKET      = 0;
constexpr auto COMPLETION_KEY_WRITE_QUEUE = 1;
constexpr auto COMPLETION_KEY_QUIT        = 2;

template <typename T>
rlbot::flat::InterfacePacketT buildInterfacePacket (T &&packet_) noexcept
{
	rlbot::flat::InterfacePacketT interfacePacket;
	interfacePacket.message.Set (std::move (packet_));
	return interfacePacket;
}

std::array<std::shared_ptr<Pool<Buffer>>, 4> makeBufferPools () noexcept
{
	std::array<std::shared_ptr<Pool<Buffer>>, 4> pools;
	for (unsigned i = 0; auto &pool : pools)
		pool = Pool<Buffer>::create ("Buffer " + std::to_string (i++));
	return pools;
}
}

///////////////////////////////////////////////////////////////////////////
class rlbot::detail::ClientImpl
{
public:
	~ClientImpl () noexcept;

	/// @brief Request service thread to terminate
	void terminate () noexcept;

	/// @brief Join service thread
	void join () noexcept;

	/// @brief Request read
	void requestRead () noexcept;

	/// @brief Request write
	void requestWrite () noexcept;

	/// @brief Request write with lock held
	/// @param lock_ Held lock
	void requestWriteLocked (std::unique_lock<std::mutex> &lock_) noexcept;
	/// @brief Get buffer from pool
	Pool<Buffer>::Ref getBuffer () noexcept;

	/// @brief Push event
	/// @param event_ Event to push
	void pushEvent (int event_) noexcept;

#ifdef _WIN32
	/// @brief WSA data
	WsaData wsaData;

	/// @brief IOCP handle
	HANDLE iocpHandle = nullptr;
	/// @brief WSARecv overlapped
	WSAOVERLAPPED inOverlapped;
	/// @brief WSASend overlapped
	WSAOVERLAPPED outOverlapped;
#elif defined(RLBOT_CPP_USE_IO_URING)
	/// @brief Read iov
	iovec readIov;
	/// @brief io uring
	io_uring ring;
	/// @brief io uring destructor
	std::unique_ptr<io_uring, void (*) (io_uring *)> ringDestructor = {nullptr, nullptr};
	/// @brief io uring submission queue mutex
	std::mutex ringSQMutex;
	/// @brief Whether io uring supports read
	bool ringRead = false;
	/// @brief Whether io uring supports write
	bool ringWrite = false;
	/// @brief Registered socket index
	SOCKET ringSocketFd;
	/// @brief Whether socket was registered
	int ringSocketFlag;
	/// @brief Discriminator for read event
	int inOverlapped;
	/// @brief Discriminator for write event
	int outOverlapped;
	/// @brief Discriminator for write queue event
	int writeQueueOverlapped;
	/// @brief Discriminator for bot wakeup event
	int botWakeupOverlapped;
	/// @brief Discriminator for quit event
	int quitOverlapped;
#else
	/// @brief Drain wakeup eventfd before inspecting state
	void drainWakeup () noexcept;

	/// @brief Flush queued outbound messages with non-blocking sendmsg
	/// @param[out] wantWrite_ Set true if more bytes remain pending (wait for POLLOUT)
	/// @return false on fatal socket error (terminate() already called)
	bool flushWrites (bool &wantWrite_) noexcept;

	/// @brief Wakeup eventfd for poll() loop
	int wakeupFd = -1;
#endif

	/// @brief Guards backend wakeup handle (iocpHandle / ringDestructor / wakeupFd) against teardown
	std::mutex wakeupMutex;

	enum class LifecycleState
	{
		Idle,
		Connecting,
		Connected,
		Joining,
	};

	/// @brief Protects lifecycleState transitions (never held across connect I/O or thread join)
	std::mutex lifecycleMutex;
	std::condition_variable lifecycleCv;
	LifecycleState lifecycleState = LifecycleState::Idle;
	std::uint64_t joinGeneration  = 0;
	/// @brief Shared-locked by sendInterfacePacket(), unique-locked by join()/connect()
	std::shared_mutex sendMutex;

	/// @brief Service thread
	std::thread serviceThread;
	/// @brief Signal to quit
	std::atomic_bool quit = false;
	/// @brief Whether manager is running
	std::atomic_bool running = false;
	/// @brief Whether outbound sends are currently accepted for the active connection
	std::atomic_bool acceptingWrites = false;

	std::condition_variable writerIdleCv;
	bool writerIdle = true;

	/// @brief Socket connected to RLBotServer
	UniqueSocket sock;

	/// @brief Output queue mutex
	std::mutex writerMutex;

	/// @brief Buffer pool
	std::array<std::shared_ptr<Pool<Buffer>>, 4> bufferPools = makeBufferPools ();
	/// @brief Buffer pool index for round-robining
	std::atomic_uint bufferPoolIndex = 0;

	/// @brief Flatbuffer builder pool
	std::shared_ptr<Pool<flatbuffers::FlatBufferBuilder>> fbbPool =
	    Pool<flatbuffers::FlatBufferBuilder>::create ("FBB");

	/// @brief Current read buffer
	Pool<Buffer>::Ref inBuffer;
	/// @brief Input begin pointer
	std::size_t inStartOffset = 0;
	/// @brief Input end pointer
	std::size_t inEndOffset = 0;

	/// @brief Current write buffer
	std::vector<IOVector> iov;
	/// @brief Output begin pointer
	std::size_t outStartOffset = 0;

	/// @brief Output queue
	std::vector<Message> outputQueue;
};

ClientImpl::~ClientImpl () noexcept
{
	terminate ();
	join ();
}

void ClientImpl::terminate () noexcept
{
	acceptingWrites.store (false, std::memory_order_release);

	{
		auto const lock = std::scoped_lock (writerMutex);
		writerIdle      = true;
	}

	writerIdleCv.notify_all ();

	quit.store (true, std::memory_order_release);

	pushEvent (COMPLETION_KEY_QUIT);
}

void ClientImpl::join () noexcept
{
	std::thread threadToJoin;
	{
		auto lock            = std::unique_lock (lifecycleMutex);
		auto const targetGen = joinGeneration;
		if (lifecycleState == LifecycleState::Joining)
		{
			lifecycleCv.wait (lock, [&] { return joinGeneration != targetGen; });
			return;
		}
		if (lifecycleState == LifecycleState::Connecting)
		{
			lifecycleCv.wait (lock, [&] {
				return joinGeneration != targetGen || lifecycleState != LifecycleState::Connecting;
			});
			if (joinGeneration != targetGen)
				return;
		}

		if (lifecycleState == LifecycleState::Idle)
			return;

		if (lifecycleState == LifecycleState::Joining)
		{
			lifecycleCv.wait (lock, [&] { return joinGeneration != targetGen; });
			return;
		}

		lifecycleState = LifecycleState::Joining;
		threadToJoin   = std::move (serviceThread);
	}

	if (threadToJoin.joinable ())
		threadToJoin.join ();

	acceptingWrites.store (false, std::memory_order_release);

	// Wait for any in-flight sendInterfacePacket() producers to finish before tearing down state.
	auto const sendDrainLock = std::unique_lock (sendMutex);

#ifdef _WIN32
	if (sock)
		CancelIoEx (reinterpret_cast<HANDLE> (sock->fd ()), nullptr);
#endif

	sock.reset ();

#ifdef _WIN32
	{
		auto const lock = std::scoped_lock (wakeupMutex);
		if (iocpHandle)
		{
			if (!CloseHandle (iocpHandle))
				error ("CloseHandle: %s\n", errorMessage ());
			iocpHandle = nullptr;
		}
	}
#elif defined(RLBOT_CPP_USE_IO_URING)
	{
		auto const lock = std::scoped_lock (wakeupMutex);
		ringDestructor.reset ();
	}
#else
	{
		auto const lock = std::scoped_lock (wakeupMutex);
		if (wakeupFd >= 0)
		{
			if (::close (wakeupFd) != 0)
				error ("close(eventfd): %s\n", std::strerror (errno));
			wakeupFd = -1;
		}
	}
#endif

	inBuffer.reset ();
	inStartOffset = 0;
	inEndOffset   = 0;

	{
		auto const lock = std::scoped_lock (writerMutex);
		writerIdle      = true;
		outStartOffset  = 0;
		iov.clear ();
		outputQueue.clear ();
	}
	writerIdleCv.notify_all ();

	quit.store (false, std::memory_order_relaxed);

	running.store (false, std::memory_order_release);

	{
		auto const lock = std::scoped_lock (lifecycleMutex);
		++joinGeneration;
		lifecycleState = LifecycleState::Idle;
	}
	lifecycleCv.notify_all ();
}

void ClientImpl::requestRead () noexcept
{
#ifdef _WIN32
	ZoneScopedNS ("requestRead", 16);

	WSABUF buffer;
	buffer.buf = reinterpret_cast<CHAR *> (inBuffer->data () + inEndOffset);
	buffer.len = inBuffer->size () - inEndOffset;

	DWORD flags = MSG_PUSH_IMMEDIATE;

	{
		ZoneScopedNS ("WSARecv", 16);
		auto const rc = WSARecv (sock->fd (), &buffer, 1, nullptr, &flags, &inOverlapped, nullptr);
		if (rc != 0 && WSAGetLastError () != WSA_IO_PENDING)
		{
			error ("WSARecv: %s\n", errorMessage (true));
			terminate ();
		}
	}
#elif defined(RLBOT_CPP_USE_IO_URING)
	ZoneScopedNS ("io_uring_prep_readv", 16);

	auto lock = std::unique_lock (ringSQMutex);

	auto const sqe = io_uring_get_sqe (&ring);
	assert (sqe);
	if (!sqe)
	{
		lock.unlock ();
		error ("io_uring_get_sqe: Queue is full\n");
		terminate ();
		return;
	}

	auto const buffer = inBuffer->data () + inEndOffset;
	auto const size   = inBuffer->size () - inEndOffset;

	if (inBuffer.preferred ()) [[likely]]
	{
		// use registered buffer
		io_uring_prep_read_fixed (sqe, ringSocketFd, buffer, size, 0, inBuffer.tag ());
	}
	else
	{
		// fallback to unregistered buffer
		if (ringRead) [[likely]]
			io_uring_prep_read (sqe, ringSocketFd, buffer, size, 0);
		else
		{
			readIov.iov_base = buffer;
			readIov.iov_len  = size;
			io_uring_prep_readv (sqe, ringSocketFd, &readIov, 1, 0);
		}
	}

	sqe->flags |= ringSocketFlag;
	io_uring_sqe_set_data (sqe, &inOverlapped);

	auto const rc = io_uring_submit (&ring);
	lock.unlock ();
	if (rc <= 0)
	{
		if (rc < 0)
			error ("io_uring_submit: %s\n", std::strerror (-rc));
		else
			error ("io_uring_submit: not submitted\n");
		terminate ();
	}
#else
	// POSIX poll() backend monitors POLLIN continuously on serviceThread.
#endif
}

void ClientImpl::requestWrite () noexcept
{
	ZoneScopedNS ("requestWrite", 16);

	auto lock = std::unique_lock (writerMutex);
	if (outputQueue.empty ())
		return;

	requestWriteLocked (lock);
}

void ClientImpl::requestWriteLocked (std::unique_lock<std::mutex> &lock_) noexcept
{
	ZoneScopedNS ("requestWriteLocked", 16);

#if !defined(_WIN32) && !defined(RLBOT_CPP_USE_IO_URING)
	lock_.unlock ();
	pushEvent (COMPLETION_KEY_WRITE_QUEUE);
	return;
#else
	if (!iov.empty ())
	{
		lock_.unlock ();
		return;
	}

	assert (!outputQueue.empty ());

	std::array<Pool<Buffer>::Ref, PREALLOCATED_BUFFERS> buffers;

	if (iov.capacity () < outputQueue.size ()) [[unlikely]]
		iov.reserve (outputQueue.size ());

	unsigned startOffset = outStartOffset;
	for (unsigned i = 0; auto const &message : outputQueue)
	{
		auto const span = message.span ();
		assert (span.size () > startOffset);

		iov.emplace_back (&span[startOffset], span.size () - startOffset);
		startOffset = 0;

		buffers[i++] = message.buffer ();

		if (i >= buffers.size ())
			break;
	}

	lock_.unlock ();

	if (!iov.empty ()) [[likely]]
	{
#ifdef _WIN32
		ZoneScopedNS ("WSASend", 16);
		auto const rc =
		    WSASend (sock->fd (), iov.data (), iov.size (), nullptr, 0, &outOverlapped, nullptr);
		if (rc != 0 && WSAGetLastError () != WSA_IO_PENDING)
		{
			error ("WSASend: %s\n", errorMessage (true));
			terminate ();
			return;
		}
#elif defined(RLBOT_CPP_USE_IO_URING)
		ZoneScopedNS ("io_uring_prep_writev", 16);

		auto lock = std::unique_lock (ringSQMutex);

		io_uring_sqe *sqe = nullptr;
		for (unsigned i = 0; auto const &iov : iov)
		{
			if (sqe)
				sqe->flags |= IOSQE_IO_LINK;

			sqe = io_uring_get_sqe (&ring);
			assert (sqe);
			if (!sqe)
			{
				lock.unlock ();
				error ("io_uring_get_sqe: Queue is full\n");
				terminate ();
				return;
			}

			sqe->flags |= ringSocketFlag;
			io_uring_sqe_set_data (sqe, &outOverlapped);

			assert (i < buffers.size ());
			auto const &buffer = buffers[i++];
			if (buffer.preferred ()) [[likely]]
			{
				// use registered buffer
				io_uring_prep_write_fixed (
				    sqe, ringSocketFd, iov.iov_base, iov.iov_len, 0, buffer.tag ());
			}
			else
			{
				// fallback to unregistered buffers
				if (ringWrite) [[likely]]
				{
					io_uring_prep_write (sqe, ringSocketFd, iov.iov_base, iov.iov_len, 0);
				}
				else
				{
					io_uring_prep_writev (sqe, ringSocketFd, &iov, 1, 0);
				}
			}
		}

		auto const rc = io_uring_submit (&ring);
		lock.unlock ();
		if (rc <= 0)
		{
			if (rc < 0)
				error ("io_uring_submit: %s\n", std::strerror (-rc));
			else
				error ("io_uring_submit: not submitted\n");
			terminate ();
			return;
		}
#endif
	}
#endif
}

#if !defined(_WIN32) && !defined(RLBOT_CPP_USE_IO_URING)
void ClientImpl::drainWakeup () noexcept
{
	std::uint64_t val = 0;
	for (;;)
	{
		auto const rc = ::read (wakeupFd, &val, sizeof (val));
		if (rc >= 0)
			continue;
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return;
		error ("eventfd read: %s\n", std::strerror (errno));
		return;
	}
}

bool ClientImpl::flushWrites (bool &wantWrite_) noexcept
{
	ZoneScopedNS ("flushWrites", 16);
	wantWrite_ = false;

#ifdef IOV_MAX
	constexpr std::size_t MAX_IOV =
	    std::min<std::size_t> (PREALLOCATED_BUFFERS, static_cast<std::size_t> (IOV_MAX));
#else
	constexpr std::size_t MAX_IOV = PREALLOCATED_BUFFERS;
#endif
	std::array<iovec, MAX_IOV> localIov;
	std::array<Pool<Buffer>::Ref, MAX_IOV> heldBuffers;

	constexpr std::size_t MAX_BATCHES_PER_FLUSH = 8;
	for (std::size_t batch = 0; batch < MAX_BATCHES_PER_FLUSH; ++batch)
	{
		if (quit.load (std::memory_order_acquire))
			return false;

		std::size_t count = 0;
		{
			auto lock = std::unique_lock (writerMutex);
			if (outputQueue.empty ())
			{
				writerIdle = true;
				lock.unlock ();
				writerIdleCv.notify_all ();
				return true;
			}

			std::size_t startOffset = outStartOffset;
			for (auto const &message : outputQueue)
			{
				auto const span = message.span ();
				assert (span.size () > startOffset);

				localIov[count].iov_base = const_cast<std::uint8_t *> (span.data () + startOffset);
				localIov[count].iov_len  = span.size () - startOffset;
				heldBuffers[count]       = message.buffer ();
				++count;

				startOffset = 0;
				if (count >= MAX_IOV)
					break;
			}
		}

		msghdr msg{};
		msg.msg_iov    = localIov.data ();
		msg.msg_iovlen = count;

		ssize_t rc;
		do
		{
			rc = ::sendmsg (sock->fd (), &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
		} while (rc < 0 && errno == EINTR);
		int const savedErrno = rc < 0 ? errno : 0;

		for (std::size_t i = 0; i < count; ++i)
			heldBuffers[i].reset ();

		if (rc < 0)
		{
			if (savedErrno == EAGAIN || savedErrno == EWOULDBLOCK)
			{
				wantWrite_ = true;
				return true;
			}

			error ("sendmsg: %s\n", std::strerror (savedErrno));
			terminate ();
			return false;
		}

		if (rc == 0)
		{
			wantWrite_ = true;
			return true;
		}

		std::size_t written = static_cast<std::size_t> (rc);
		{
			auto lock = std::unique_lock (writerMutex);
			auto it   = std::begin (outputQueue);
			while (written > 0)
			{
				assert (it != std::end (outputQueue));
				auto const size = it->sizeWithHeader ();
				auto const rem  = size - outStartOffset;

				if (written < rem) [[unlikely]]
				{
					ZoneScopedNS ("partial write", 16);
					outStartOffset += written;
					written = 0;
					break;
				}

				written -= rem;
				outStartOffset = 0;
				++it;
			}

			if (it != std::begin (outputQueue)) [[likely]]
				outputQueue.erase (std::begin (outputQueue), it);

			if (outputQueue.empty ())
			{
				writerIdle = true;
				lock.unlock ();
				writerIdleCv.notify_all ();
				return true;
			}
		}

		if (batch + 1 == MAX_BATCHES_PER_FLUSH)
		{
			wantWrite_ = true;
			return true;
		}
	}

	return true;
}
#endif

Pool<Buffer>::Ref ClientImpl::getBuffer () noexcept
{
	// reduce lock contention by spreading requests across multiple pools
	auto const index = bufferPoolIndex.fetch_add (1, std::memory_order_relaxed);
	return bufferPools[index % bufferPools.size ()]->getObject ();
}

void ClientImpl::pushEvent (int event_) noexcept
{
#ifdef _WIN32
	auto const lock = std::scoped_lock (wakeupMutex);
	if (iocpHandle)
	{
		auto const rc = PostQueuedCompletionStatus (iocpHandle, 0, event_, nullptr);
		if (!rc)
			error ("PostQueuedCompletionStatus: %s\n", errorMessage ());
	}
#elif defined(RLBOT_CPP_USE_IO_URING)
	bool failed = false;
	{
		auto const wlock = std::scoped_lock (wakeupMutex);
		if (ringDestructor)
		{
			auto lock = std::unique_lock (ringSQMutex);

			auto const sqe = io_uring_get_sqe (&ring);
			assert (sqe);
			if (!sqe)
			{
				lock.unlock ();
				error ("io_uring_get_sqe: Queue is full\n");
				failed = true;
			}
			else
			{
				io_uring_prep_nop (sqe);

				if (event_ == COMPLETION_KEY_QUIT)
					io_uring_sqe_set_data (sqe, &quitOverlapped);

				auto const rc = io_uring_submit (&ring);
				lock.unlock ();
				if (rc <= 0)
				{
					if (rc < 0)
						error ("io_uring_submit: %s\n", std::strerror (-rc));
					else
						error ("io_uring_submit: not submitted\n");
					failed = true;
				}
			}
		}
	}
	if (failed && event_ != COMPLETION_KEY_QUIT)
		terminate ();
#else
	(void)event_;
	auto const lock = std::scoped_lock (wakeupMutex);
	if (wakeupFd < 0)
		return;

	std::uint64_t const one = 1;
	for (;;)
	{
		auto const rc = ::write (wakeupFd, &one, sizeof (one));
		if (rc == static_cast<ssize_t> (sizeof (one)))
			return;
		if (rc < 0 && errno == EINTR)
			continue;
		if (rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return;
		error ("eventfd write: %s\n", std::strerror (errno));
		return;
	}
#endif
}

///////////////////////////////////////////////////////////////////////////
Client::~Client () noexcept
{
	if (m_impl)
	{
		m_impl->terminate ();
		m_impl->join ();
	}
}

Client::Client () noexcept : m_impl (new ClientImpl{})
{
}

Client::Client (Client &&) noexcept = default;

Client &Client::operator= (Client &&) noexcept = default;

bool Client::connect (char const *const host_, char const *const service_) noexcept
{
	{
		auto const lock = std::scoped_lock (m_impl->lifecycleMutex);
		if (m_impl->lifecycleState != ClientImpl::LifecycleState::Idle)
		{
			error ("Already connected\n");
			return false;
		}
		m_impl->quit.store (false, std::memory_order_release);
		m_impl->lifecycleState = ClientImpl::LifecycleState::Connecting;
	}

	struct ConnectGuard
	{
		ClientImpl *impl;
		bool committed = false;
		~ConnectGuard () noexcept
		{
			if (!committed)
			{
				impl->sock.reset ();
#ifdef _WIN32
				{
					auto const lock = std::scoped_lock (impl->wakeupMutex);
					if (impl->iocpHandle)
					{
						CloseHandle (impl->iocpHandle);
						impl->iocpHandle = nullptr;
					}
				}
#elif defined(RLBOT_CPP_USE_IO_URING)
				{
					auto const lock = std::scoped_lock (impl->wakeupMutex);
					impl->ringDestructor.reset ();
				}
#else
				{
					auto const lock = std::scoped_lock (impl->wakeupMutex);
					if (impl->wakeupFd >= 0)
					{
						::close (impl->wakeupFd);
						impl->wakeupFd = -1;
					}
				}
#endif
				{
					auto const lock      = std::scoped_lock (impl->lifecycleMutex);
					++impl->joinGeneration;
					impl->lifecycleState = ClientImpl::LifecycleState::Idle;
				}
				impl->lifecycleCv.notify_all ();
			}
		}
	} connectGuard{m_impl.get ()};

#if defined(_WIN32) || defined(RLBOT_CPP_USE_IO_URING)
	// Reset buffer pools (POSIX keeps constructor-initialized pools immutable across reconnects)
	for (unsigned i = 0; auto &pool : m_impl->bufferPools)
		pool = Pool<Buffer>::create ("Buffer " + std::to_string (i++));
#endif

#ifdef _WIN32
	if (!m_impl->wsaData.init ())
		return false;
#endif

	// resolve host/port
	SockAddr addr;
	if (!SockAddr::resolve (host_, service_, addr))
	{
		error ("Failed to lookup [%s]:%s\n", host_, service_);
		return false;
	}

	auto sock = Socket::create (addr.domain (), Socket::eStream);
	if (!sock || !sock->setNoDelay () || !sock->setRecvBufferSize (SOCKET_BUFFER_SIZE) ||
	    !sock->setSendBufferSize (SOCKET_BUFFER_SIZE) || !sock->connect (addr))
		return false;

#ifdef _WIN32
	{
		auto const handle = CreateIoCompletionPort (
		    reinterpret_cast<HANDLE> (sock->fd ()), nullptr, COMPLETION_KEY_SOCKET, 0);
		if (!handle)
			return false;
		auto const lock    = std::scoped_lock (m_impl->wakeupMutex);
		m_impl->iocpHandle = handle;
	}
#elif defined(RLBOT_CPP_USE_IO_URING)
	{
		auto const rc = io_uring_queue_init (64, &m_impl->ring, 0);
		if (rc < 0)
		{
			error ("io_uring_queue_init: %s\n", std::strerror (-rc));
			return false;
		}

		auto const lock        = std::scoped_lock (m_impl->wakeupMutex);
		m_impl->ringDestructor = {&m_impl->ring, &io_uring_queue_exit};
	}

	{
		auto const probe = io_uring_get_probe_ring (&m_impl->ring);
		if (!probe)
			error ("io_uring_get_probe_ring: failed to probe\n");
		else
		{
			if (io_uring_opcode_supported (probe, IORING_OP_READ))
				m_impl->ringRead = true;

			if (io_uring_opcode_supported (probe, IORING_OP_WRITE))
				m_impl->ringWrite = true;

			io_uring_free_probe (probe);
		}
	}

	{
		auto const fd = sock->fd ();
		auto const rc = io_uring_register_files (&m_impl->ring, &fd, 1);
		if (rc < 0)
		{
			// doesn't work on WSL?
			error ("io_uring_register_files: %s\n", std::strerror (-rc));
			m_impl->ringSocketFd   = fd;
			m_impl->ringSocketFlag = 0;
		}
		else
		{
			m_impl->ringSocketFd   = 0;
			m_impl->ringSocketFlag = IOSQE_FIXED_FILE;
		}
	}

	{
		// reset buffer pools
		for (unsigned i = 0; auto &pool : m_impl->bufferPools)
			pool = Pool<Buffer>::create ("Buffer " + std::to_string (i++));

		// preallocate some buffers to register
		std::vector<Pool<Buffer>::Ref> buffers;
		std::vector<iovec> iovs;
		buffers.reserve (PREALLOCATED_BUFFERS);
		for (unsigned i = 0; i < PREALLOCATED_BUFFERS; ++i)
		{
			auto &buffer = buffers.emplace_back (m_impl->getBuffer ());
			auto &iov    = iovs.emplace_back ();
			iov.iov_base = buffer->data ();
			iov.iov_len  = buffer->size ();

			buffer.setTag (i);
		}

		auto const rc = io_uring_register_buffers (&m_impl->ring, iovs.data (), iovs.size ());
		if (rc < 0)
		{
			warning ("io_uring_register_buffers: %s; using unregistered buffers\n",
			    std::strerror (-rc));
		}
		else
		{
			for (auto &buffer : buffers)
				buffer.setPreferred (true);
		}
	}
#endif

	if (m_impl->quit.load (std::memory_order_acquire))
		return false;

	m_impl->sock = std::move (sock);

#if !defined(_WIN32) && !defined(RLBOT_CPP_USE_IO_URING)
	if (!m_impl->sock->setNonBlocking (true))
		return false;

	auto const wfd = ::eventfd (0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (wfd < 0)
	{
		error ("eventfd: %s\n", std::strerror (errno));
		return false;
	}

	{
		auto const sendLock = std::unique_lock (m_impl->sendMutex);
		{
			auto const wlock = std::scoped_lock (m_impl->wakeupMutex);
			m_impl->wakeupFd = wfd;
		}

		if (m_impl->quit.load (std::memory_order_acquire))
			return false;

		m_impl->inBuffer      = m_impl->getBuffer ();
		m_impl->inStartOffset = 0;
		m_impl->inEndOffset   = 0;

		{
			auto const lock = std::scoped_lock (m_impl->writerMutex);
			m_impl->outputQueue.clear ();
			m_impl->outputQueue.reserve (128);
			m_impl->outStartOffset = 0;
			m_impl->writerIdle     = true;
			m_impl->acceptingWrites.store (true, std::memory_order_release);
		}
	}

	m_impl->running.store (true, std::memory_order_release);
	m_impl->serviceThread = std::thread (&Client::serviceThread, this);
#else
	{
		auto const sendLock = std::unique_lock (m_impl->sendMutex);
		if (m_impl->quit.load (std::memory_order_acquire))
			return false;

		auto const lock = std::scoped_lock (m_impl->writerMutex);
		m_impl->outputQueue.clear ();
		m_impl->outputQueue.reserve (128);
		m_impl->outStartOffset = 0;
		m_impl->writerIdle     = true;
		m_impl->acceptingWrites.store (true, std::memory_order_release);
	}

	m_impl->serviceThread = std::thread (&Client::serviceThread, this);

	m_impl->inBuffer = m_impl->getBuffer ();

	m_impl->requestRead ();

	m_impl->running.store (true, std::memory_order_release);
#endif

	{
		auto const lock        = std::scoped_lock (m_impl->lifecycleMutex);
		m_impl->lifecycleState = ClientImpl::LifecycleState::Connected;
		connectGuard.committed = true;
	}
	m_impl->lifecycleCv.notify_all ();

	return true;
}

bool Client::connected () const noexcept
{
	return m_impl->running.load (std::memory_order_acquire);
}

void Client::terminate () noexcept
{
	m_impl->terminate ();
}

void Client::join () noexcept
{
	m_impl->join ();
}

void Client::sendInterfacePacket (rlbot::flat::InterfacePacketT const &packet_) noexcept
{
	if (!m_impl->acceptingWrites.load (std::memory_order_acquire) ||
	    m_impl->quit.load (std::memory_order_acquire))
		return;

	auto const sendLock = std::shared_lock (m_impl->sendMutex);
	if (!m_impl->acceptingWrites.load (std::memory_order_acquire) ||
	    m_impl->quit.load (std::memory_order_acquire))
		return;

	auto fbb = m_impl->fbbPool->getObject ();
	fbb->Finish (rlbot::flat::CreateInterfacePacket (*fbb, &packet_));

	auto const size = fbb->GetSize ();
	if (size > std::numeric_limits<std::uint16_t>::max ()) [[unlikely]]
	{
		warning ("Message payload is too large to encode (%u bytes)\n", size);
		return;
	}

	auto buffer = m_impl->getBuffer ();
	assert (buffer->size () >= size + Message::HEADER_SIZE);

	// encode header
	buffer->operator[] (0) = size >> CHAR_BIT;
	buffer->operator[] (1) = size;

	// copy payload
	if (size > 0) [[likely]]
		std::memcpy (&buffer->operator[] (Message::HEADER_SIZE), fbb->GetBufferPointer (), size);

	{
		auto lock          = std::unique_lock (m_impl->writerMutex);
		m_impl->writerIdle = false;
		m_impl->outputQueue.emplace_back (std::move (buffer));

		if (m_impl->outputQueue.size () == 1)
		{
			assert (m_impl->iov.empty ());
			m_impl->requestWriteLocked (lock);
			return;
		}
	}

#if _WIN32
	auto const rc =
	    PostQueuedCompletionStatus (m_impl->iocpHandle, 0, COMPLETION_KEY_WRITE_QUEUE, nullptr);
	if (!rc)
	{
		error ("PostQueuedCompletionStatus: %s\n", errorMessage ());
		m_impl->terminate ();
	}
#elif defined(RLBOT_CPP_USE_IO_URING)
	auto lock = std::unique_lock (m_impl->ringSQMutex);

	auto const sqe = io_uring_get_sqe (&m_impl->ring);
	assert (sqe);
	if (!sqe)
	{
		lock.unlock ();
		error ("io_uring_get_sqe: Queue is full\n");
		m_impl->terminate ();
		return;
	}

	io_uring_prep_nop (sqe);

	io_uring_sqe_set_data (sqe, &m_impl->writeQueueOverlapped);

	auto const rc = io_uring_submit (&m_impl->ring);
	lock.unlock ();
	if (rc <= 0)
	{
		if (rc < 0)
			error ("io_uring_submit: %s\n", std::strerror (-rc));
		else
			error ("io_uring_submit: not submitted\n");
		m_impl->terminate ();
	}
#else
	// Queue was already non-empty; serviceThread will drain the newly appended item
	// before clearing wantWrite or going back to poll() without POLLOUT.
#endif
}

void Client::sendDisconnectSignal (rlbot::flat::DisconnectSignalT packet_) noexcept
{
	ZoneScopedNS ("enqueue DisconnectSignal", 16);
	sendInterfacePacket (buildInterfacePacket (std::move (packet_)));
}

void Client::sendStartCommand (rlbot::flat::StartCommandT packet_) noexcept
{
	ZoneScopedNS ("enqueue StartCommand", 16);
	sendInterfacePacket (buildInterfacePacket (std::move (packet_)));
}

void Client::sendMatchConfiguration (rlbot::flat::MatchConfigurationT packet_) noexcept
{
	ZoneScopedNS ("enqueue MatchConfiguration", 16);
	sendInterfacePacket (buildInterfacePacket (std::move (packet_)));
}

void Client::sendPlayerInput (rlbot::flat::PlayerInputT packet_) noexcept
{
	ZoneScopedNS ("enqueue PlayerInput", 16);
	sendInterfacePacket (buildInterfacePacket (std::move (packet_)));
}

void Client::sendDesiredGameState (rlbot::flat::DesiredGameStateT packet_) noexcept
{
	ZoneScopedNS ("enqueue DesiredGameState", 16);
	sendInterfacePacket (buildInterfacePacket (std::move (packet_)));
}

void Client::sendRenderGroup (rlbot::flat::RenderGroupT packet_) noexcept
{
	ZoneScopedNS ("enqueue RenderGroup", 16);
	sendInterfacePacket (buildInterfacePacket (std::move (packet_)));
}

void Client::sendRemoveRenderGroup (rlbot::flat::RemoveRenderGroupT packet_) noexcept
{
	ZoneScopedNS ("enqueue RemoveRenderGroup", 16);
	sendInterfacePacket (buildInterfacePacket (std::move (packet_)));
}

void Client::sendMatchComm (rlbot::flat::MatchCommT packet_) noexcept
{
	ZoneScopedNS ("enqueue MatchComm", 16);
	sendInterfacePacket (buildInterfacePacket (std::move (packet_)));
}

void Client::sendConnectionSettings (rlbot::flat::ConnectionSettingsT packet_) noexcept
{
	ZoneScopedNS ("enqueue ConnectionSettings", 16);
	sendInterfacePacket (buildInterfacePacket (std::move (packet_)));
}

void Client::sendStopCommand (rlbot::flat::StopCommandT packet_) noexcept
{
	ZoneScopedNS ("enqueue StopCommand", 16);
	sendInterfacePacket (buildInterfacePacket (std::move (packet_)));
}

void Client::sendSetLoadout (rlbot::flat::SetLoadoutT packet_) noexcept
{
	ZoneScopedNS ("enqueue SetLoadout", 16);
	sendInterfacePacket (buildInterfacePacket (std::move (packet_)));
}

void Client::sendInitComplete (rlbot::flat::InitCompleteT packet_) noexcept
{
	ZoneScopedNS ("enqueue InitComplete", 16);
	sendInterfacePacket (buildInterfacePacket (std::move (packet_)));
}

void Client::sendRenderingStatus (rlbot::flat::RenderingStatusT packet_) noexcept
{
	ZoneScopedNS ("enqueue RenderingStatus", 16);
	sendInterfacePacket (buildInterfacePacket (std::move (packet_)));
}

void Client::handleMessage (detail::Message &message_) noexcept
{
	auto const packet = message_.corePacket (true);
	if (!packet) [[unlikely]]
		error ("Invalid core packet received\n");
	else
		handleCorePacket (packet);
}

void Client::handleCorePacket (rlbot::flat::CorePacket const *const packet_) noexcept
{
	switch (packet_->message_type ())
	{
	case rlbot::flat::CoreMessage::DisconnectSignal:
		handleDisconnectSignal (packet_->message_as_DisconnectSignal ());
		break;

	case rlbot::flat::CoreMessage::GamePacket:
		handleGamePacket (packet_->message_as_GamePacket ());
		break;

	case rlbot::flat::CoreMessage::FieldInfo:
		handleFieldInfo (packet_->message_as_FieldInfo ());
		break;

	case rlbot::flat::CoreMessage::MatchConfiguration:
		handleMatchConfiguration (packet_->message_as_MatchConfiguration ());
		break;

	case rlbot::flat::CoreMessage::MatchComm:
		handleMatchComm (packet_->message_as_MatchComm ());
		break;

	case rlbot::flat::CoreMessage::BallPrediction:
		handleBallPrediction (packet_->message_as_BallPrediction ());
		break;

	case rlbot::flat::CoreMessage::ControllableTeamInfo:
		handleControllableTeamInfo (packet_->message_as_ControllableTeamInfo ());
		break;

	case rlbot::flat::CoreMessage::RenderingStatus:
		handleRenderingStatus (packet_->message_as_RenderingStatus ());
		break;

	default:
		// Unknown packet type
		break;
	}
}

void Client::handleDisconnectSignal (rlbot::flat::DisconnectSignal const *const packet_) noexcept
{
	(void)packet_;
}

void Client::handleGamePacket (rlbot::flat::GamePacket const *const packet_) noexcept
{
	(void)packet_;
}

void Client::handleFieldInfo (rlbot::flat::FieldInfo const *const packet_) noexcept
{
	(void)packet_;
}

void Client::handleMatchConfiguration (
    rlbot::flat::MatchConfiguration const *const packet_) noexcept
{
	(void)packet_;
}

void Client::handleMatchComm (rlbot::flat::MatchComm const *const packet_) noexcept
{
	(void)packet_;
}

void Client::handleBallPrediction (rlbot::flat::BallPrediction const *const packet_) noexcept
{
	(void)packet_;
}

void Client::handleControllableTeamInfo (
    rlbot::flat::ControllableTeamInfo const *const packet_) noexcept
{
	(void)packet_;
}

void Client::handleRenderingStatus (rlbot::flat::RenderingStatus const *const packet_) noexcept
{
	(void)packet_;
}

void Client::serviceThread () noexcept
{
#ifdef TRACY_ENABLE
	tracy::SetThreadName ("serviceThread");
#endif

	struct RunningGuard
	{
		ClientImpl *impl;
		~RunningGuard () noexcept
		{
			impl->running.store (false, std::memory_order_release);
		}
	} runningGuard{m_impl.get ()};

#if !defined(_WIN32) && !defined(RLBOT_CPP_USE_IO_URING)
	while (!m_impl->quit.load (std::memory_order_acquire)) [[likely]]
	{
		m_impl->drainWakeup ();

		if (m_impl->quit.load (std::memory_order_acquire)) [[unlikely]]
			break;

		bool wantWrite = false;
		if (!m_impl->flushWrites (wantWrite))
			break;

		if (m_impl->quit.load (std::memory_order_acquire)) [[unlikely]]
			break;

		pollfd pfds[2]{};
		pfds[0].fd     = m_impl->sock->fd ();
		pfds[0].events = POLLIN | (wantWrite ? POLLOUT : 0);
		pfds[1].fd     = m_impl->wakeupFd;
		pfds[1].events = POLLIN;

		int rc;
		{
			ZoneScopedNS ("poll", 16);
			do
			{
				rc = ::poll (pfds, 2, -1);
			} while (rc < 0 && errno == EINTR);
		}

		if (rc < 0)
		{
			error ("poll: %s\n", std::strerror (errno));
			break;
		}

		if (pfds[1].revents & (POLLERR | POLLNVAL)) [[unlikely]]
		{
			error ("poll: wakeup fd error (revents=0x%x)\n", pfds[1].revents);
			break;
		}

		if (pfds[0].revents & POLLNVAL) [[unlikely]]
		{
			error ("poll: socket fd invalid\n");
			break;
		}

		if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))
		{
			bool sawDataOrEof            = false;
			constexpr int MAX_READ_ITERS = 32;
			for (int iter = 0;
			     iter < MAX_READ_ITERS && !m_impl->quit.load (std::memory_order_acquire);
			     ++iter)
			{
				auto const buffer = m_impl->inBuffer->data () + m_impl->inEndOffset;
				auto const size   = m_impl->inBuffer->size () - m_impl->inEndOffset;
				assert (size > 0);

				ssize_t n;
				do
				{
					n = ::recv (m_impl->sock->fd (), buffer, size, MSG_DONTWAIT);
				} while (n < 0 && errno == EINTR);

				if (n > 0)
				{
					sawDataOrEof = true;
					handleRead (static_cast<std::size_t> (n));
					if (!m_impl->quit.load (std::memory_order_acquire))
					{
						bool dummyWantWrite = false;
						if (!m_impl->flushWrites (dummyWantWrite))
							break;
					}
				}
				else if (n == 0)
				{
					sawDataOrEof = true;
					handleRead (0);
					break;
				}
				else
				{
					if (errno == EAGAIN || errno == EWOULDBLOCK)
						break;
					error ("recv: %s\n", std::strerror (errno));
					m_impl->terminate ();
					break;
				}
			}

			if (!sawDataOrEof && (pfds[0].revents & (POLLERR | POLLHUP)) &&
			    !m_impl->quit.load (std::memory_order_acquire))
			{
				int sockErr          = 0;
				socklen_t sockErrLen = sizeof (sockErr);
				if (::getsockopt (
				        m_impl->sock->fd (), SOL_SOCKET, SO_ERROR, &sockErr, &sockErrLen) == 0 &&
				    sockErr != 0)
					error ("socket error: %s\n", std::strerror (sockErr));
				else
					error ("poll: socket hangup/error (revents=0x%x)\n", pfds[0].revents);
				break;
			}
		}
	}

	m_impl->terminate ();
#else
	while (!m_impl->quit.load (std::memory_order_relaxed)) [[likely]]
	{
#if _WIN32
		OVERLAPPED *overlapped = nullptr;
		ULONG_PTR key;
		DWORD count;

		{
			ZoneScopedNS ("GetQueuedCompletionStatus", 16);
			auto const rc =
			    GetQueuedCompletionStatus (m_impl->iocpHandle, &count, &key, &overlapped, INFINITE);
			if (!rc)
			{
				error ("GetQueuedCompletionStatus: %s\n", errorMessage ());
				break;
			}
		}
#else
		auto const [rc, cqe] = [this] {
			io_uring_cqe *cqe;
			if (io_uring_peek_cqe (&m_impl->ring, &cqe) == 0)
				return std::make_pair (0, cqe);

			auto const rc = io_uring_wait_cqe (&m_impl->ring, &cqe);
			return std::make_pair (rc, cqe);
		}();

		if (rc == -EINTR)
			continue;
		else if (rc < 0)
		{
			error ("io_uring_wait_cqe: %s\n", std::strerror (-rc));
			break;
		}

		if (cqe->res == -ECANCELED)
		{
			io_uring_cqe_seen (&m_impl->ring, cqe);
			continue;
		}

		auto const overlapped = static_cast<int const *> (io_uring_cqe_get_data (cqe));
		assert (overlapped);
		if (!overlapped)
		{
			error ("Internal error\n");
			io_uring_cqe_seen (&m_impl->ring, cqe);
			break;
		}

		auto const key   = *overlapped;
		auto const count = cqe->res;

		io_uring_cqe_seen (&m_impl->ring, cqe);

		if (count < 0)
		{
			error ("io_uring_wait_cqe: %s\n", std::strerror (-count));
			break;
		}
#endif

		switch (key)
		{
		case COMPLETION_KEY_SOCKET:
			if (overlapped == &m_impl->inOverlapped)
				handleRead (count);
			else if (overlapped == &m_impl->outOverlapped)
				handleWrite (count);
			break;

		case COMPLETION_KEY_WRITE_QUEUE:
			m_impl->requestWrite ();
			break;

		case COMPLETION_KEY_QUIT:
			// chain to next thread
			m_impl->terminate ();
			return;
		}
	}

	m_impl->terminate ();
#endif
}

void Client::handleRead (std::size_t count_) noexcept
{
	ZoneScopedNS ("handleRead", 16);

	if (count_ == 0)
	{
		// peer disconnected
		m_impl->terminate ();
		return;
	}

	if (static_cast<unsigned> (count_) == m_impl->inBuffer->size () - m_impl->inEndOffset)
	    [[unlikely]]
	{
		// we read all the way to the end of the buffer; there's probably more to read
		ZoneScopedNS ("partial read", 16);
		warning ("Partial read %zd bytes\n", count_);
	}

	// move end pointer
	m_impl->inEndOffset += static_cast<unsigned> (count_);

	assert (m_impl->inEndOffset >= m_impl->inStartOffset);
	while (m_impl->inEndOffset - m_impl->inStartOffset >= Message::HEADER_SIZE)
	    [[likely]] // need to read complete header
	{
		auto const available = m_impl->inEndOffset - m_impl->inStartOffset;

		auto message    = Message (m_impl->inBuffer, m_impl->inStartOffset);
		auto const size = message.sizeWithHeader ();
		if (size > available) [[unlikely]]
		{
			// need to read more data for complete message
			if (m_impl->inEndOffset == m_impl->inBuffer->size ()) [[unlikely]]
			{
				// our buffer is supposed to be large enough to fit any message
				assert (m_impl->inStartOffset != 0);

				// total message exceeds buffer boundary; move to new buffer
				ZoneScopedNS ("move message", 16);
				auto buffer = m_impl->getBuffer ();
				std::memcpy (buffer->data (),
				    &m_impl->inBuffer->operator[] (m_impl->inStartOffset),
				    available);
				m_impl->inBuffer = std::move (buffer);

				m_impl->inEndOffset -= m_impl->inStartOffset;
				m_impl->inStartOffset = 0;
			}

			break;
		}

		handleMessage (message);

		m_impl->inStartOffset += size;
	}

	if (m_impl->inStartOffset == m_impl->inEndOffset) [[likely]]
	{
		// complete packet read so start next read on a new buffer to avoid partial reads
		m_impl->inBuffer      = m_impl->getBuffer ();
		m_impl->inStartOffset = 0;
		m_impl->inEndOffset   = 0;
	}
	else if (m_impl->inEndOffset == m_impl->inBuffer->size ()) [[unlikely]]
	{
		// Partial header (< HEADER_SIZE bytes) at buffer end; copy to a fresh buffer for next read
		auto const available = m_impl->inEndOffset - m_impl->inStartOffset;
		assert (m_impl->inStartOffset != 0);
		ZoneScopedNS ("move partial header", 16);
		auto buffer = m_impl->getBuffer ();
		std::memcpy (buffer->data (),
		    &m_impl->inBuffer->operator[] (m_impl->inStartOffset),
		    available);
		m_impl->inBuffer      = std::move (buffer);
		m_impl->inEndOffset   = available;
		m_impl->inStartOffset = 0;
	}

	m_impl->requestRead ();
}

void Client::handleWrite (std::size_t count_) noexcept
{
	ZoneScopedNS ("handleWrite", 16);

	auto lock = std::unique_lock (m_impl->writerMutex);

	assert (m_impl->iov.size () <= m_impl->outputQueue.size ());
	assert (!m_impl->outputQueue.empty ());

	auto it  = std::begin (m_impl->outputQueue);
	auto it2 = std::begin (m_impl->iov);
	while (count_ > 0)
	{
		assert (it != std::end (m_impl->outputQueue));
		auto const size = it->sizeWithHeader ();
		auto const rem  = size - m_impl->outStartOffset;

		if (count_ < rem) [[unlikely]]
		{
			// partial write
			ZoneScopedNS ("partial write", 16);
			m_impl->outStartOffset += static_cast<unsigned> (count_);
			warning ("Partial write\n");
			break;
		}

		count_ -= rem;
		m_impl->outStartOffset = 0;

		++it;
		++it2;
	}

	if (it != std::begin (m_impl->outputQueue)) [[likely]]
	{
		m_impl->outputQueue.erase (std::begin (m_impl->outputQueue), it);
		m_impl->iov.erase (std::begin (m_impl->iov), it2);
	}

	assert (m_impl->iov.size () <= m_impl->outputQueue.size ());
	if (m_impl->outputQueue.empty ())
	{
		m_impl->writerIdle = true;
		lock.unlock ();
		m_impl->writerIdleCv.notify_all ();
		return;
	}

	m_impl->requestWriteLocked (lock);
}
