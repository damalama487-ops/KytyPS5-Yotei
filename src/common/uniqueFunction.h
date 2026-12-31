// Modified 2026-12-21: R6 128-byte inline SBO for Common::UniqueFunction (GPL-2.0-only).
#ifndef KYTY_COMMON_UNIQUEFUNCTION_H_
#define KYTY_COMMON_UNIQUEFUNCTION_H_

#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace Common {

template <typename Result, typename... Args>
class UniqueFunction {
	static constexpr size_t kSmallSize  = 128;
	static constexpr size_t kSmallAlign = alignof(std::max_align_t);

	struct Ops {
		Result (*invoke)(void*, Args&&...);
		void (*move)(void* dst, void* src) noexcept;
		void (*destroy)(void*) noexcept;
	};

	template <typename Fn>
	static constexpr bool kFitsSmall =
	    sizeof(Fn) <= kSmallSize && alignof(Fn) <= kSmallAlign && std::is_nothrow_move_constructible_v<Fn>;

	template <typename Fn>
	static const Ops* SmallOps() noexcept {
		static constexpr Ops ops {
		    [](void* storage, Args&&... args) -> Result {
			    return (*static_cast<Fn*>(storage))(std::forward<Args>(args)...);
		    },
		    [](void* dst, void* src) noexcept {
			    ::new (dst) Fn(std::move(*static_cast<Fn*>(src)));
			    static_cast<Fn*>(src)->~Fn();
		    },
		    [](void* storage) noexcept { static_cast<Fn*>(storage)->~Fn(); },
		};
		return &ops;
	}

	template <typename Fn>
	static const Ops* HeapOps() noexcept {
		static constexpr Ops ops {
		    [](void* storage, Args&&... args) -> Result {
			    auto* ptr = *static_cast<Fn**>(storage);
			    return (*ptr)(std::forward<Args>(args)...);
		    },
		    [](void* dst, void* src) noexcept {
			    auto** s = static_cast<Fn**>(src);
			    *static_cast<Fn**>(dst) = *s;
			    *s = nullptr;
		    },
		    [](void* storage) noexcept {
			    auto** p = static_cast<Fn**>(storage);
			    delete *p;
			    *p = nullptr;
		    },
		};
		return &ops;
	}

	void Reset() noexcept {
		if (m_ops != nullptr) {
			m_ops->destroy(&m_storage);
			m_ops = nullptr;
		}
	}

public:
	UniqueFunction() noexcept = default;
	UniqueFunction(std::nullptr_t) noexcept {}

	template <typename Function,
	          typename Decayed = std::decay_t<Function>,
	          typename = std::enable_if_t<!std::is_same_v<Decayed, UniqueFunction>>>
	UniqueFunction(Function&& function) {
		if constexpr (kFitsSmall<Decayed>) {
			::new (&m_storage) Decayed(std::forward<Function>(function));
			m_ops = SmallOps<Decayed>();
		} else {
			*reinterpret_cast<Decayed**>(&m_storage) = new Decayed(std::forward<Function>(function));
			m_ops                                    = HeapOps<Decayed>();
		}
	}

	~UniqueFunction() noexcept { Reset(); }

	UniqueFunction(UniqueFunction&& other) noexcept : m_ops(other.m_ops) {
		if (m_ops != nullptr) {
			m_ops->move(&m_storage, &other.m_storage);
			other.m_ops = nullptr;
		}
	}

	UniqueFunction& operator=(UniqueFunction&& other) noexcept {
		if (this != &other) {
			Reset();
			m_ops = other.m_ops;
			if (m_ops != nullptr) {
				m_ops->move(&m_storage, &other.m_storage);
				other.m_ops = nullptr;
			}
		}
		return *this;
	}

	UniqueFunction(const UniqueFunction&)            = delete;
	UniqueFunction& operator=(const UniqueFunction&) = delete;

	Result operator()(Args... args) const {
		return m_ops->invoke(const_cast<std::byte*>(m_storage), std::forward<Args>(args)...);
	}

	explicit operator bool() const noexcept { return m_ops != nullptr; }

private:
	alignas(kSmallAlign) std::byte m_storage[kSmallSize] {};
	const Ops*                     m_ops = nullptr;
};

} // namespace Common

#endif // KYTY_COMMON_UNIQUEFUNCTION_H_
