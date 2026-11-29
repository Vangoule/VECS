#pragma once
#include "vecs/utils/stable_sort.hpp"
#include "action.hpp"
#include "request_order.hpp"
#include "config.hpp"
#include "event.hpp"
#include "sync.hpp"
#include "type_id.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace VECS
{
	/*Identifies a registered listener. IDs are never reused, so removing one never affects another.*/
	using ListenerId = uint64_t;

	/*Interface for class-based listeners.*/
	template<isEventType EventType>
	class EventListener
	{
	public:
		virtual ~EventListener() = default;
		virtual void handleEvent(const EventType& event) = 0;
	};

	class EventManager;

	/*RAII registration returned by EventManager::subscribe; the listener is removed when this is destroyed.
	  Safe to outlive the EventManager.*/
	class [[nodiscard]] Subscription
	{
	public:
		Subscription() = default;
		Subscription(Subscription&& other) noexcept { *this = std::move(other); }
		Subscription& operator=(Subscription&& other) noexcept
		{
			if (this != &other)
			{
				unsubscribe();
				m_manager = std::move(other.m_manager);
				m_typeId = other.m_typeId;
				m_id = other.m_id;
				other.m_manager.reset();
			}
			return *this;
		}
		Subscription(const Subscription&) = delete;
		Subscription& operator=(const Subscription&) = delete;
		~Subscription() { unsubscribe(); }

		/*Removes the listener now. Returns true if it was still registered.*/
		inline bool unsubscribe();

		/*Keeps the listener registered forever and returns its ID for manual removal.*/
		ListenerId release()
		{
			m_manager.reset();
			return m_id;
		}

		bool isActive() const { return !m_manager.expired(); }

	private:
		friend class EventManager;
		Subscription(std::weak_ptr<EventManager*> manager, uint64_t typeId, ListenerId id)
			: m_manager(std::move(manager)), m_typeId(typeId), m_id(id)
		{
		}

		std::weak_ptr<EventManager*> m_manager;
		uint64_t m_typeId = 0;
		ListenerId m_id = 0;
	};

	/*Synchronous, type-safe event dispatch. Emitting is O(listeners) with an O(1) channel lookup.
	  Listeners may add or remove listeners (including themselves) while an event is being emitted:
	  removals take effect immediately, additions take effect from the next emit.

	  Threading: subscribing, removing and emitEvent are main-thread operations. queueEvent is thread-safe:
	  use it from worker threads (parallel systems / parallel iteration); queued events are delivered on the
	  main thread by dispatchQueued(), which ECS::tick calls every frame.*/
	class EventManager
	{
	public:
		EventManager() = default;
		EventManager(const EventManager&) = delete;
		EventManager& operator=(const EventManager&) = delete;

		/*Registers a callable taking (const EventType&). Stays registered until removed by ID.*/
		template<isEventType EventType, typename Function>
			requires std::invocable<Function&, const EventType&>
		ListenerId addEventListener(Function&& func)
		{
			return channel<EventType>().add(std::forward<Function>(func), nullptr, m_nextId++);
		}

		/*Registers a class-based listener; it must be removed (or outlive the manager).*/
		template<isEventType EventType>
		ListenerId addEventListener(EventListener<EventType>* listener)
		{
			VECS_ASSERT(listener != nullptr, "Listener must not be null");
			return channel<EventType>().add([listener](const EventType& e) { listener->handleEvent(e); }, listener, m_nextId++);
		}

		/*Like addEventListener, but the returned Subscription removes the listener when destroyed.*/
		template<isEventType EventType, typename Function>
			requires std::invocable<Function&, const EventType&>
		Subscription subscribe(Function&& func)
		{
			return Subscription(m_token, typeHash<EventType>, addEventListener<EventType>(std::forward<Function>(func)));
		}

		template<isEventType EventType>
		Subscription subscribe(EventListener<EventType>* listener)
		{
			return Subscription(m_token, typeHash<EventType>, addEventListener<EventType>(listener));
		}

		/*Removes a listener by ID, returns true if it was registered.*/
		template<isEventType EventType>
		bool removeEventListener(ListenerId id)
		{
			return removeById(typeHash<EventType>, id);
		}

		/*Removes a class-based listener, returns true if it was registered.*/
		template<isEventType EventType>
		bool removeEventListener(EventListener<EventType>* listener)
		{
			auto* ch = findChannel<EventType>();
			return ch && ch->removeOwner(listener);
		}

		/*Calls every listener of EventType immediately.*/
		template<isEventType EventType>
		void emitEvent(const EventType& event)
		{
			if (auto* ch = findChannel<EventType>())
				ch->emit(event);
		}

		template<isEventType EventType>
		bool hasListeners() const
		{
			auto* ch = findChannel<EventType>();
			return ch && ch->listenerCount() > 0;
		}

		/*Thread-safe: stores a copy of the event and delivers it on the next dispatchQueued().*/
		template<isEventType EventType>
		void queueEvent(EventType event)
		{
			Action action([this, e = std::move(event)] { emitEvent(e); });
			const RequestKey key = detail::nextRequestKey();
			std::lock_guard lock(m_queueLock);
			m_queued.push_back(QueuedEvent{ key, std::move(action) });
		}

		/*Delivers queued events in request-key order (see RequestKey), so events queued from worker threads
		  arrive in the same order every time. Events queued while dispatching are delivered on the next
		  call. Main thread only.*/
		void dispatchQueued()
		{
			{
				std::lock_guard lock(m_queueLock);
				if (m_queued.empty())
					return;
				m_dispatching.swap(m_queued);
			}
			detail::stableSort(m_dispatching, m_sortScratch, [](const QueuedEvent& a, const QueuedEvent& b) { return a.key < b.key; });
			for (auto& queued : m_dispatching)
				queued.action.call();
			m_dispatching.clear();
		}

		size_t queuedCount() const
		{
			std::lock_guard lock(m_queueLock);
			return m_queued.size();
		}

	private:
		friend class Subscription;

		struct ChannelBase
		{
			virtual ~ChannelBase() = default;
			virtual bool remove(ListenerId id) = 0;
		};

		template<isEventType EventType>
		struct Channel final : ChannelBase
		{
			struct Entry
			{
				ListenerId id;
				const void* owner;
				std::function<void(const EventType&)> func; /*empty once removed during an emit*/
			};

			std::vector<Entry> entries;
			std::vector<Entry> pending; /*added during an emit*/
			uint32_t emitDepth = 0;
			bool hasRemoved = false;

			template<typename Function>
			ListenerId add(Function&& func, const void* owner, ListenerId id)
			{
				(emitDepth > 0 ? pending : entries).push_back({ id, owner, std::forward<Function>(func) });
				return id;
			}

			template<typename Predicate>
			bool removeIf(Predicate&& pred)
			{
				bool removed = false;
				auto eraseFrom = [&](std::vector<Entry>& list, bool deferred) {
					for (auto it = list.begin(); it != list.end();)
					{
						if (it->func && pred(*it))
						{
							removed = true;
							if (deferred)
							{
								it->func = nullptr;
								hasRemoved = true;
								++it;
							}
							else
							{
								it = list.erase(it);
							}
						}
						else
						{
							++it;
						}
					}
				};
				eraseFrom(entries, emitDepth > 0);
				eraseFrom(pending, false);
				return removed;
			}

			bool remove(ListenerId id) override
			{
				return removeIf([id](const Entry& e) { return e.id == id; });
			}

			bool removeOwner(const void* owner)
			{
				return removeIf([owner](const Entry& e) { return e.owner == owner; });
			}

			void emit(const EventType& event)
			{
				++emitDepth;
				struct Finish
				{
					Channel& ch;
					~Finish() { if (--ch.emitDepth == 0) ch.flush(); }
				} finish{ *this };

				/*Index loop: entries never reallocates during an emit because additions go to pending.*/
				const size_t count = entries.size();
				for (size_t i = 0; i < count; ++i)
				{
					if (entries[i].func)
						entries[i].func(event);
				}
			}

			void flush()
			{
				if (hasRemoved)
				{
					std::erase_if(entries, [](const Entry& e) { return !e.func; });
					hasRemoved = false;
				}
				for (auto& e : pending)
					entries.push_back(std::move(e));
				pending.clear();
			}

			size_t listenerCount() const { return entries.size() + pending.size(); }
		};

		template<isEventType EventType>
		Channel<EventType>& channel()
		{
			auto& slot = m_channels[typeHash<EventType>];
			if (!slot)
				slot = std::make_unique<Channel<EventType>>();
			return static_cast<Channel<EventType>&>(*slot);
		}

		template<isEventType EventType>
		Channel<EventType>* findChannel() const
		{
			const auto* slot = m_channels.find(typeHash<EventType>);
			return slot ? static_cast<Channel<EventType>*>(slot->get()) : nullptr;
		}

		bool removeById(uint64_t typeId, ListenerId id)
		{
			auto* slot = m_channels.find(typeId);
			return slot && *slot && (*slot)->remove(id);
		}

		detail::TypeMap<std::unique_ptr<ChannelBase>> m_channels; /*keyed by event type hash*/
		struct QueuedEvent
		{
			RequestKey key;
			Action action;
		};
		std::vector<QueuedEvent> m_queued;
		std::vector<QueuedEvent> m_dispatching;
		std::vector<QueuedEvent> m_sortScratch;
		mutable SpinLock m_queueLock;
		ListenerId m_nextId = 1;
		std::shared_ptr<EventManager*> m_token = std::make_shared<EventManager*>(this); /*lets Subscriptions detect destruction*/
	};

	inline bool Subscription::unsubscribe()
	{
		auto token = m_manager.lock();
		m_manager.reset();
		return token && (*token)->removeById(m_typeId, m_id);
	}
}
