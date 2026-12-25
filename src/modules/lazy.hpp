// @brief utils.lazy —— P2300 (std::execution) 完整对齐实现与基于 thread_pool 的惰性协程任务库。
module;

#if defined(_MSC_VER)
#include <intrin.h>
#endif

export module utils.lazy;

import std;
import utils.aver;
export import utils.concurrency;

// @brief C++26 P2300 (std::execution) 对齐实现：零堆分配原语、stop token、env、sender/receiver、算子、thread_pool 调度器与协程互通。
export namespace exec {

	namespace detail {
		inline void cpu_relax() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
			_mm_pause();
#elif defined(_MSC_VER) && (defined(_M_ARM64) || defined(_M_ARM64EC))
			__yield();
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
			__builtin_ia32_pause();
#elif (defined(__GNUC__) || defined(__clang__)) && defined(__aarch64__)
			asm volatile("yield" ::: "memory");
#else
			std::this_thread::yield();
#endif
		}
	}

	// =========================================================================
	// 1. Stop Tokens (P2300R10)
	// =========================================================================

	template <typename Token>
	concept stoppable_token =
		requires(const Token tok) {
			{ tok.stop_requested() } noexcept -> std::same_as<bool>;
			{ tok.stop_possible() } noexcept -> std::same_as<bool>;
			{ Token(tok) } noexcept;
			{ Token(std::move(tok)) } noexcept;
			{ tok == tok } noexcept -> std::same_as<bool>;
		} &&
		std::copy_constructible<Token> &&
		std::move_constructible<Token> &&
		std::is_nothrow_copy_constructible_v<Token> &&
		std::is_nothrow_move_constructible_v<Token>;

	template <typename Token>
	concept unstoppable_token =
		stoppable_token<Token> &&
		requires {
			{ std::bool_constant<Token::stop_possible()>{} } -> std::same_as<std::false_type>;
		};

	template <typename Token, typename CB, typename Initializer = CB>
	concept stoppable_callback_for =
		std::invocable<CB> &&
		std::constructible_from<CB, Initializer> &&
		requires { typename Token::template callback_type<CB>; } &&
		std::constructible_from<typename Token::template callback_type<CB>, const Token&, Initializer>;

	// @brief 永不停止令牌：零开销且编译期 stop_possible() == false。
	struct never_stop_token {
		template <typename>
		struct callback_type {
			template <typename Init>
			explicit constexpr callback_type(never_stop_token, Init&&) noexcept {}
		};
		[[nodiscard]] static constexpr bool stop_requested() noexcept { return false; }
		[[nodiscard]] static constexpr bool stop_possible() noexcept { return false; }
		[[nodiscard]] constexpr bool operator==(const never_stop_token&) const noexcept = default;
	};

	class inplace_stop_source;
	class inplace_stop_token;

	namespace detail {
		struct inplace_stop_cb_base {
			inplace_stop_cb_base* next{ nullptr };
			inplace_stop_cb_base** prev_next{ nullptr };
			void (*exec_fn)(inplace_stop_cb_base*) noexcept { nullptr };
			std::atomic<bool> completed{ false };
			bool* removed_flag{ nullptr };
			void execute() noexcept { exec_fn(this); }
		};
	}

	// @brief 零堆分配原位停止源：栈侵入式双链表 + 回调自销毁/并发解绑同步。
	class inplace_stop_source {
		static constexpr std::uint8_t kStopRequested = 1u;
		static constexpr std::uint8_t kLocked = 2u;

		mutable std::atomic<std::uint8_t> state_{ 0 };
		mutable detail::inplace_stop_cb_base* head_{ nullptr };
		std::thread::id notifying_thread_{};

		std::uint8_t lock() const noexcept {
			std::uint8_t old = state_.load(std::memory_order_relaxed);
			for (;;) {
				if ((old & kLocked) != 0) {
					detail::cpu_relax();
					old = state_.load(std::memory_order_relaxed);
					continue;
				}
				if (state_.compare_exchange_weak(
					old, static_cast<std::uint8_t>(old | kLocked),
					std::memory_order_acquire, std::memory_order_relaxed)) {
					return old;
				}
			}
		}
		void unlock(std::uint8_t next_state) const noexcept {
			state_.store(next_state, std::memory_order_release);
		}

		friend class inplace_stop_token;
		template <typename> friend class inplace_stop_callback;

		bool register_callback(detail::inplace_stop_cb_base* cb) const noexcept {
			std::uint8_t s = lock();
			if ((s & kStopRequested) != 0) {
				unlock(s);
				cb->execute();
				return false;
			}
			cb->next = head_;
			if (head_) head_->prev_next = &cb->next;
			cb->prev_next = &head_;
			head_ = cb;
			unlock(s);
			return true;
		}

		void deregister_callback(detail::inplace_stop_cb_base* cb) const noexcept {
			std::uint8_t s = lock();
			if (cb->prev_next != nullptr) {
				*cb->prev_next = cb->next;
				if (cb->next) cb->next->prev_next = cb->prev_next;
				cb->prev_next = nullptr;
				cb->next = nullptr;
				unlock(s);
				return;
			}
			if (notifying_thread_ == std::this_thread::get_id()) {
				if (cb->removed_flag) *cb->removed_flag = true;
				unlock(s);
				return;
			}
			unlock(s);
			while (!cb->completed.load(std::memory_order_acquire)) {
				detail::cpu_relax();
			}
		}

	public:
		inplace_stop_source() noexcept = default;
		inplace_stop_source(const inplace_stop_source&) = delete;
		inplace_stop_source& operator=(const inplace_stop_source&) = delete;
		~inplace_stop_source() noexcept = default;

		[[nodiscard]] inplace_stop_token get_token() const noexcept;
		[[nodiscard]] static constexpr bool stop_possible() noexcept { return true; }
		[[nodiscard]] bool stop_requested() const noexcept {
			return (state_.load(std::memory_order_acquire) & kStopRequested) != 0;
		}

		bool request_stop() noexcept {
			std::uint8_t s = lock();
			if ((s & kStopRequested) != 0) {
				unlock(s);
				return false;
			}
			s |= kStopRequested;
			notifying_thread_ = std::this_thread::get_id();
			while (head_ != nullptr) {
				detail::inplace_stop_cb_base* cb = head_;
				head_ = cb->next;
				if (head_) head_->prev_next = &head_;
				cb->prev_next = nullptr;
				cb->next = nullptr;
				bool removed = false;
				cb->removed_flag = &removed;
				unlock(s);
				cb->execute();
				s = lock();
				if (!removed) {
					cb->removed_flag = nullptr;
					cb->completed.store(true, std::memory_order_release);
				}
			}
			notifying_thread_ = std::thread::id{};
			unlock(s);
			return true;
		}
	};

	template <typename CB> class inplace_stop_callback;

	// @brief 轻量原位停止令牌。
	class inplace_stop_token {
		const inplace_stop_source* source_{ nullptr };
		friend class inplace_stop_source;
		template <typename> friend class inplace_stop_callback;
		explicit inplace_stop_token(const inplace_stop_source* s) noexcept : source_(s) {}

	public:
		template <typename CB>
		using callback_type = inplace_stop_callback<CB>;

		inplace_stop_token() noexcept = default;
		[[nodiscard]] bool stop_requested() const noexcept {
			return source_ != nullptr && source_->stop_requested();
		}
		[[nodiscard]] bool stop_possible() const noexcept { return source_ != nullptr; }
		[[nodiscard]] bool operator==(const inplace_stop_token&) const noexcept = default;
	};

	inline inplace_stop_token inplace_stop_source::get_token() const noexcept {
		return inplace_stop_token(this);
	}

	// @brief 零堆分配原位停止回调。
	template <typename CB>
	class inplace_stop_callback : private detail::inplace_stop_cb_base {
		const inplace_stop_source* source_{ nullptr };
		CB cb_;

		static void run(detail::inplace_stop_cb_base* self) noexcept {
			auto* typed = static_cast<inplace_stop_callback*>(self);
			std::move(typed->cb_)();
		}

	public:
		template <typename Init>
			requires std::constructible_from<CB, Init>
		explicit inplace_stop_callback(inplace_stop_token tok, Init&& init) noexcept(
			std::is_nothrow_constructible_v<CB, Init>)
			: cb_(std::forward<Init>(init)) {
			exec_fn = &run;
			if (tok.source_ != nullptr && tok.source_->register_callback(this)) {
				source_ = tok.source_;
			}
		}
		inplace_stop_callback(const inplace_stop_callback&) = delete;
		inplace_stop_callback& operator=(const inplace_stop_callback&) = delete;
		~inplace_stop_callback() noexcept {
			if (source_ != nullptr) source_->deregister_callback(this);
		}
	};

	template <typename CB>
	inplace_stop_callback(inplace_stop_token, CB) -> inplace_stop_callback<CB>;

	// =========================================================================
	// 2. Queries, Environments & Domain
	// =========================================================================

	struct forwarding_query_t {
		template <typename Q>
		[[nodiscard]] constexpr bool operator()(const Q& q) const noexcept {
			if constexpr (requires { { q.query(*this) } noexcept -> std::convertible_to<bool>; }) {
				return static_cast<bool>(q.query(*this));
			} else {
				return false;
			}
		}
	};
	inline constexpr forwarding_query_t forwarding_query{};

	struct get_allocator_t {
		template <typename Env>
			requires requires(const Env& e, const get_allocator_t& q) { e.query(q); }
		[[nodiscard]] constexpr auto operator()(const Env& e) const noexcept { return e.query(*this); }
		template <typename Env>
			requires (!requires(const Env& e, const get_allocator_t& q) { e.query(q); })
		[[nodiscard]] constexpr auto operator()(const Env&) const noexcept { return std::allocator<void>{}; }
		[[nodiscard]] constexpr bool query(forwarding_query_t) const noexcept { return true; }
	};
	inline constexpr get_allocator_t get_allocator{};

	struct get_stop_token_t {
		template <typename Env>
			requires requires(const Env& e, const get_stop_token_t& q) { e.query(q); }
		[[nodiscard]] constexpr auto operator()(const Env& e) const noexcept { return e.query(*this); }
		template <typename Env>
			requires (!requires(const Env& e, const get_stop_token_t& q) { e.query(q); })
		[[nodiscard]] constexpr never_stop_token operator()(const Env&) const noexcept { return {}; }
		[[nodiscard]] constexpr bool query(forwarding_query_t) const noexcept { return true; }
	};
	inline constexpr get_stop_token_t get_stop_token{};

	struct empty_env {};

	struct get_env_t {
		template <typename T>
			requires requires(const std::remove_cvref_t<T>& t) { { t.get_env() } noexcept; }
		[[nodiscard]] constexpr decltype(auto) operator()(const T& t) const noexcept { return t.get_env(); }
		template <typename T>
			requires (!requires(const std::remove_cvref_t<T>& t) { { t.get_env() } noexcept; })
		[[nodiscard]] constexpr empty_env operator()(const T&) const noexcept { return {}; }
	};
	inline constexpr get_env_t get_env{};

	struct default_domain {};

	struct get_domain_t {
		template <typename Env>
			requires requires(const Env& e, const get_domain_t& q) { e.query(q); }
		[[nodiscard]] constexpr auto operator()(const Env& e) const noexcept { return e.query(*this); }
		template <typename Env>
			requires (!requires(const Env& e, const get_domain_t& q) { e.query(q); })
		[[nodiscard]] constexpr default_domain operator()(const Env&) const noexcept { return {}; }
		[[nodiscard]] constexpr bool query(forwarding_query_t) const noexcept { return true; }
	};
	inline constexpr get_domain_t get_domain{};

	struct get_scheduler_t {
		template <typename Env>
			requires requires(const Env& e, const get_scheduler_t& q) { e.query(q); }
		[[nodiscard]] constexpr auto operator()(const Env& e) const noexcept { return e.query(*this); }
		[[nodiscard]] constexpr bool query(forwarding_query_t) const noexcept { return true; }
	};
	inline constexpr get_scheduler_t get_scheduler{};

	struct get_delegation_scheduler_t {
		template <typename Env>
			requires requires(const Env& e, const get_delegation_scheduler_t& q) { e.query(q); }
		[[nodiscard]] constexpr auto operator()(const Env& e) const noexcept { return e.query(*this); }
		[[nodiscard]] constexpr bool query(forwarding_query_t) const noexcept { return true; }
	};
	inline constexpr get_delegation_scheduler_t get_delegation_scheduler{};

	template <typename Tag>
	struct get_completion_scheduler_t {
		template <typename Env>
			requires requires(const Env& e, const get_completion_scheduler_t<Tag>& q) { e.query(q); }
		[[nodiscard]] constexpr auto operator()(const Env& e) const noexcept { return e.query(*this); }
		[[nodiscard]] constexpr bool query(forwarding_query_t) const noexcept { return true; }
	};
	template <typename Tag>
	inline constexpr get_completion_scheduler_t<Tag> get_completion_scheduler{};

	enum class forward_progress_guarantee { concurrent, parallel, weakly_parallel };

	struct get_forward_progress_guarantee_t {
		template <typename Sch>
			requires requires(const Sch& s, const get_forward_progress_guarantee_t& q) { { s.query(q) } noexcept; }
		[[nodiscard]] constexpr auto operator()(const Sch& s) const noexcept { return s.query(*this); }
		template <typename Sch>
			requires (!requires(const Sch& s, const get_forward_progress_guarantee_t& q) { { s.query(q) } noexcept; })
		[[nodiscard]] constexpr forward_progress_guarantee operator()(const Sch&) const noexcept {
			return forward_progress_guarantee::weakly_parallel;
		}
	};
	inline constexpr get_forward_progress_guarantee_t get_forward_progress_guarantee{};

	// @brief 单个查询-值属性对。
	template <typename Query, typename Value>
	struct prop {
		[[no_unique_address]] Query q;
		[[no_unique_address]] Value v;
		[[nodiscard]] constexpr const Value& query(Query) const noexcept { return v; }
	};
	template <typename Query, typename Value>
	prop(Query, Value) -> prop<Query, Value>;

	namespace detail {
		template <typename Query, std::size_t I, typename... Envs>
		struct env_query_index : std::integral_constant<std::size_t, I> {};

		template <typename Query, std::size_t I, typename First, typename... Rest>
		struct env_query_index<Query, I, First, Rest...>
			: std::conditional_t<
				  requires(const First& e, Query q) { e.query(q); },
				  std::integral_constant<std::size_t, I>,
				  env_query_index<Query, I + 1, Rest...>> {};
	}

	// @brief 组合环境：按顺序查询子环境。
	template <typename... Envs>
	struct env {
		std::tuple<Envs...> envs;

		constexpr env() noexcept = default;
		constexpr env(Envs... es) noexcept((std::is_nothrow_move_constructible_v<Envs> && ...))
			requires (sizeof...(Envs) > 0)
			: envs(std::move(es)...) {}

		template <typename Query>
			requires (detail::env_query_index<Query, 0, Envs...>::value < sizeof...(Envs))
		[[nodiscard]] constexpr decltype(auto) query(Query q) const noexcept {
			constexpr std::size_t I = detail::env_query_index<Query, 0, Envs...>::value;
			return std::get<I>(envs).query(q);
		}
	};
	template <typename... Envs>
	env(Envs...) -> env<std::decay_t<Envs>...>;

	// =========================================================================
	// 3. Completion Channels & Signatures
	// =========================================================================

	struct set_value_t {
		template <typename R, typename... As>
			requires requires(R&& r, As&&... as) { std::forward<R>(r).set_value(std::forward<As>(as)...); }
		constexpr void operator()(R&& r, As&&... as) const noexcept {
			std::forward<R>(r).set_value(std::forward<As>(as)...);
		}
	};
	inline constexpr set_value_t set_value{};

	struct set_error_t {
		template <typename R, typename E>
			requires requires(R&& r, E&& e) { std::forward<R>(r).set_error(std::forward<E>(e)); }
		constexpr void operator()(R&& r, E&& e) const noexcept {
			std::forward<R>(r).set_error(std::forward<E>(e));
		}
	};
	inline constexpr set_error_t set_error{};

	struct set_stopped_t {
		template <typename R>
			requires requires(R&& r) { std::forward<R>(r).set_stopped(); }
		constexpr void operator()(R&& r) const noexcept {
			std::forward<R>(r).set_stopped();
		}
	};
	inline constexpr set_stopped_t set_stopped{};

	template <typename... Sigs>
	struct completion_signatures {};

	struct get_completion_signatures_t {
		template <typename S, typename Env = empty_env>
			requires requires { std::remove_cvref_t<S>::template get_completion_signatures<Env>(); }
		constexpr auto operator()(S&&, Env&& = {}) const noexcept {
			return std::remove_cvref_t<S>::template get_completion_signatures<Env>();
		}
		template <typename S, typename Env = empty_env>
			requires (!requires { std::remove_cvref_t<S>::template get_completion_signatures<Env>(); }) &&
			         requires { typename std::remove_cvref_t<S>::completion_signatures; }
		constexpr auto operator()(S&&, Env&& = {}) const noexcept {
			return typename std::remove_cvref_t<S>::completion_signatures{};
		}
	};
	inline constexpr get_completion_signatures_t get_completion_signatures{};

	template <typename Sndr, typename Env = empty_env>
	using completion_signatures_of_t =
		decltype(get_completion_signatures(std::declval<Sndr>(), std::declval<Env>()));

	namespace detail {
		template <typename...> using empty_value_sigs_t = completion_signatures<>;

		template <typename T> struct is_completion_signatures : std::false_type {};
		template <typename... Sigs> struct is_completion_signatures<completion_signatures<Sigs...>> : std::true_type {};

		template <typename... Ts> struct type_list {};

		template <typename... Lists> struct concat_lists;
		template <> struct concat_lists<> { using type = type_list<>; };
		template <typename... Ts> struct concat_lists<type_list<Ts...>> { using type = type_list<Ts...>; };
		template <typename... A, typename... B, typename... Rest>
		struct concat_lists<type_list<A...>, type_list<B...>, Rest...>
			: concat_lists<type_list<A..., B...>, Rest...> {};

		template <typename T, typename List> struct contains_type : std::false_type {};
		template <typename T, typename... Us>
		struct contains_type<T, type_list<Us...>> : std::bool_constant<(std::same_as<T, Us> || ...)> {};

		template <typename List, typename Acc = type_list<>> struct unique_list;
		template <typename Acc> struct unique_list<type_list<>, Acc> { using type = Acc; };
		template <typename H, typename... T, typename... A>
		struct unique_list<type_list<H, T...>, type_list<A...>>
			: unique_list<type_list<T...>,
				std::conditional_t<contains_type<H, type_list<A...>>::value,
					type_list<A...>, type_list<A..., H>>> {};

		template <typename List, template <typename...> class Template> struct apply_list;
		template <typename... Ts, template <typename...> class Template>
		struct apply_list<type_list<Ts...>, Template> { using type = Template<Ts...>; };

		template <typename Sig, template <typename...> class Tuple>
		struct value_sig_filter { using type = type_list<>; };
		template <typename... As, template <typename...> class Tuple>
		struct value_sig_filter<set_value_t(As...), Tuple> { using type = type_list<Tuple<As...>>; };

		template <typename Sig> struct error_sig_filter { using type = type_list<>; };
		template <typename E> struct error_sig_filter<set_error_t(E)> { using type = type_list<E>; };

		template <typename Sig> inline constexpr bool is_stopped_sig = false;
		template <> inline constexpr bool is_stopped_sig<set_stopped_t()> = true;

		template <typename Sigs, template <typename...> class Tuple, template <typename...> class Variant>
		struct value_types_helper;
		template <typename... Sigs, template <typename...> class Tuple, template <typename...> class Variant>
		struct value_types_helper<completion_signatures<Sigs...>, Tuple, Variant> {
			using raw = typename concat_lists<typename value_sig_filter<Sigs, Tuple>::type...>::type;
			using uniq = typename unique_list<raw>::type;
			using type = typename apply_list<uniq, Variant>::type;
		};

		template <typename Sigs, template <typename...> class Variant> struct error_types_helper;
		template <typename... Sigs, template <typename...> class Variant>
		struct error_types_helper<completion_signatures<Sigs...>, Variant> {
			using raw = typename concat_lists<typename error_sig_filter<Sigs>::type...>::type;
			using uniq = typename unique_list<raw>::type;
			using type = typename apply_list<uniq, Variant>::type;
		};

		template <typename Sigs> struct sends_stopped_helper : std::false_type {};
		template <typename... Sigs> struct sends_stopped_helper<completion_signatures<Sigs...>>
			: std::bool_constant<(is_stopped_sig<Sigs> || ...)> {};

		template <typename... SigSets> struct merge_sigs;
		template <> struct merge_sigs<> { using type = completion_signatures<>; };
		template <typename... Sigs> struct merge_sigs<completion_signatures<Sigs...>> {
			using type = typename apply_list<typename unique_list<type_list<Sigs...>>::type, completion_signatures>::type;
		};
		template <typename... A, typename... B, typename... Rest>
		struct merge_sigs<completion_signatures<A...>, completion_signatures<B...>, Rest...>
			: merge_sigs<completion_signatures<A..., B...>, Rest...> {};

		template <typename Sigs> struct first_value_tuple { using type = std::tuple<>; };
		template <typename... As, typename... Rest>
		struct first_value_tuple<completion_signatures<set_value_t(As...), Rest...>> {
			using type = std::tuple<std::decay_t<As>...>;
		};
		template <typename Other, typename... Rest>
		struct first_value_tuple<completion_signatures<Other, Rest...>>
			: first_value_tuple<completion_signatures<Rest...>> {};

		// 确保 std::variant 存储永远至少包含 std::monostate（避免实例化 std::variant<>）。
		template <typename List> struct prepend_monostate;
		template <typename... Ts> struct prepend_monostate<type_list<Ts...>> {
			using type = typename apply_list<typename unique_list<type_list<std::monostate, Ts...>>::type, std::variant>::type;
		};

		template <typename Sigs, template <typename...> class Tuple>
		struct nonempty_value_variant;
		template <typename... Sigs, template <typename...> class Tuple>
		struct nonempty_value_variant<completion_signatures<Sigs...>, Tuple> {
			using raw = typename concat_lists<typename value_sig_filter<Sigs, Tuple>::type...>::type;
			using type = typename prepend_monostate<raw>::type;
		};

		template <typename Sigs> struct nonempty_error_variant;
		template <typename... Sigs>
		struct nonempty_error_variant<completion_signatures<Sigs...>> {
			using raw = typename concat_lists<typename error_sig_filter<Sigs>::type...>::type;
			using type = typename prepend_monostate<raw>::type;
		};

		// 命名空间作用域签名映射模板（避免类模板内显式特化的跨编译器限制）。
		template <typename Sig, template <typename...> class SetValue,
			template <typename> class SetError, typename SetStopped>
		struct transform_one_sig { using type = completion_signatures<>; };
		template <typename... As, template <typename...> class SetValue,
			template <typename> class SetError, typename SetStopped>
		struct transform_one_sig<set_value_t(As...), SetValue, SetError, SetStopped> {
			using type = SetValue<As...>;
		};
		template <typename E, template <typename...> class SetValue,
			template <typename> class SetError, typename SetStopped>
		struct transform_one_sig<set_error_t(E), SetValue, SetError, SetStopped> {
			using type = SetError<E>;
		};
		template <template <typename...> class SetValue,
			template <typename> class SetError, typename SetStopped>
		struct transform_one_sig<set_stopped_t(), SetValue, SetError, SetStopped> {
			using type = SetStopped;
		};

		enum class upon_channel { value, error, stopped };

		template <typename Sig, typename Fn, upon_channel Ch>
		struct upon_map_one { using type = completion_signatures<Sig>; };
		template <typename... As, typename Fn>
		struct upon_map_one<set_value_t(As...), Fn, upon_channel::value> {
			using R = std::invoke_result_t<Fn, As...>;
			using type = std::conditional_t<std::is_void_v<R>,
				completion_signatures<set_value_t(), set_error_t(std::exception_ptr)>,
				completion_signatures<set_value_t(R), set_error_t(std::exception_ptr)>>;
		};
		template <typename E, typename Fn>
		struct upon_map_one<set_error_t(E), Fn, upon_channel::error> {
			using R = std::invoke_result_t<Fn, E>;
			using type = std::conditional_t<std::is_void_v<R>,
				completion_signatures<set_value_t(), set_error_t(std::exception_ptr)>,
				completion_signatures<set_value_t(R), set_error_t(std::exception_ptr)>>;
		};
		template <typename Fn>
		struct upon_map_one<set_stopped_t(), Fn, upon_channel::stopped> {
			using R = std::invoke_result_t<Fn>;
			using type = std::conditional_t<std::is_void_v<R>,
				completion_signatures<set_value_t(), set_error_t(std::exception_ptr)>,
				completion_signatures<set_value_t(R), set_error_t(std::exception_ptr)>>;
		};

		template <typename Sigs, typename Fn, upon_channel Ch> struct upon_map_all;
		template <typename... Sigs, typename Fn, upon_channel Ch>
		struct upon_map_all<completion_signatures<Sigs...>, Fn, Ch> {
			using type = typename merge_sigs<typename upon_map_one<Sigs, Fn, Ch>::type...>::type;
		};
	}

	template <typename Sndr, typename Env = empty_env,
		template <typename...> class Tuple = std::tuple,
		template <typename...> class Variant = std::variant>
	using value_types_of_t =
		typename detail::value_types_helper<completion_signatures_of_t<Sndr, Env>, Tuple, Variant>::type;

	template <typename Sndr, typename Env = empty_env,
		template <typename...> class Variant = std::variant>
	using error_types_of_t =
		typename detail::error_types_helper<completion_signatures_of_t<Sndr, Env>, Variant>::type;

	template <typename Sndr, typename Env = empty_env>
	inline constexpr bool sends_stopped =
		detail::sends_stopped_helper<completion_signatures_of_t<Sndr, Env>>::value;

	template <typename... Sigs>
	using merge_completion_signatures_t = typename detail::merge_sigs<Sigs...>::type;

	template <typename Sigs,
		typename Additional = completion_signatures<>,
		template <typename...> class SetValue = completion_signatures,
		template <typename> class SetError = completion_signatures,
		typename SetStopped = completion_signatures<set_stopped_t()>>
	struct transform_completion_signatures_helper;

	template <typename... Sigs, typename Additional,
		template <typename...> class SetValue, template <typename> class SetError, typename SetStopped>
	struct transform_completion_signatures_helper<
		completion_signatures<Sigs...>, Additional, SetValue, SetError, SetStopped> {
		using type = typename detail::merge_sigs<
			Additional,
			typename detail::transform_one_sig<Sigs, SetValue, SetError, SetStopped>::type...>::type;
	};

	template <typename Sndr, typename Env = empty_env,
		typename Additional = completion_signatures<>,
		template <typename...> class SetValue = completion_signatures,
		template <typename> class SetError = completion_signatures,
		typename SetStopped = completion_signatures<set_stopped_t()>>
	using transform_completion_signatures =
		typename transform_completion_signatures_helper<
			completion_signatures_of_t<Sndr, Env>, Additional, SetValue, SetError, SetStopped>::type;

	// =========================================================================
	// 4. Core Concepts, CPOs & Pipe Closure
	// =========================================================================

	struct receiver_t {};
	template <typename R>
	inline constexpr bool enable_receiver =
		std::derived_from<typename std::remove_cvref_t<R>::receiver_concept, receiver_t>;

	template <typename R>
	concept receiver =
		enable_receiver<R> &&
		std::move_constructible<std::remove_cvref_t<R>> &&
		std::constructible_from<std::remove_cvref_t<R>, R> &&
		requires(const std::remove_cvref_t<R>& r) { { get_env(r) } noexcept; };

	namespace detail {
		template <typename R, typename Sig> inline constexpr bool receiver_accepts_sig = false;
		template <typename R, typename... As>
		inline constexpr bool receiver_accepts_sig<R, set_value_t(As...)> =
			requires(R&& r, As&&... as) { set_value(std::forward<R>(r), std::forward<As>(as)...); };
		template <typename R, typename E>
		inline constexpr bool receiver_accepts_sig<R, set_error_t(E)> =
			requires(R&& r, E&& e) { set_error(std::forward<R>(r), std::forward<E>(e)); };
		template <typename R>
		inline constexpr bool receiver_accepts_sig<R, set_stopped_t()> =
			requires(R&& r) { set_stopped(std::forward<R>(r)); };

		template <typename R, typename Sigs> inline constexpr bool receiver_of_impl = false;
		template <typename R, typename... Sigs>
		inline constexpr bool receiver_of_impl<R, completion_signatures<Sigs...>> =
			(receiver_accepts_sig<R, Sigs> && ...);
	}

	template <typename R, typename Completions>
	concept receiver_of = receiver<R> && detail::receiver_of_impl<R, Completions>;

	struct operation_state_t {};

	struct start_t {
		template <typename Op>
			requires requires(Op& op) { { op.start() } noexcept; }
		constexpr void operator()(Op& op) const noexcept { op.start(); }
	};
	inline constexpr start_t start{};

	template <typename Op>
	concept operation_state =
		std::derived_from<typename Op::operation_state_concept, operation_state_t> &&
		std::is_object_v<Op> &&
		requires(Op& op) { { start(op) } noexcept; };

	struct sender_t {};
	template <typename S>
	inline constexpr bool enable_sender =
		std::derived_from<typename std::remove_cvref_t<S>::sender_concept, sender_t>;

	template <typename S>
	concept sender =
		enable_sender<S> &&
		std::move_constructible<std::remove_cvref_t<S>> &&
		std::constructible_from<std::remove_cvref_t<S>, S>;

	template <typename S, typename Env = empty_env>
	concept sender_in =
		sender<S> &&
		requires(S&& s, Env&& e) { { get_completion_signatures(std::forward<S>(s), std::forward<Env>(e)) }; } &&
		detail::is_completion_signatures<completion_signatures_of_t<S, Env>>::value;

	template <typename S>
	concept dependent_sender = sender<S> && !sender_in<S, empty_env>;

	struct connect_t {
		template <typename S, typename R>
			requires sender<S> && receiver<R> &&
			         requires(S&& s, R&& r) { std::forward<S>(s).connect(std::forward<R>(r)); }
		constexpr auto operator()(S&& s, R&& r) const {
			return std::forward<S>(s).connect(std::forward<R>(r));
		}
	};
	inline constexpr connect_t connect{};

	template <typename S, typename R>
	using connect_result_t = decltype(connect(std::declval<S>(), std::declval<R>()));

	template <typename S, typename R>
	concept sender_to =
		sender_in<S, decltype(get_env(std::declval<const std::remove_cvref_t<R>&>()))> &&
		receiver_of<R, completion_signatures_of_t<S, decltype(get_env(std::declval<const std::remove_cvref_t<R>&>()))>> &&
		requires(S&& s, R&& r) { { connect(std::forward<S>(s), std::forward<R>(r)) } -> operation_state; };

	struct scheduler_t {};

	struct schedule_t {
		template <typename Sch>
			requires requires(Sch&& s) { { std::forward<Sch>(s).schedule() } -> sender; }
		constexpr auto operator()(Sch&& s) const {
			return std::forward<Sch>(s).schedule();
		}
	};
	inline constexpr schedule_t schedule{};

	template <typename Sch>
	using schedule_result_t = decltype(schedule(std::declval<Sch>()));

	template <typename Sch>
	concept scheduler =
		std::derived_from<typename std::remove_cvref_t<Sch>::scheduler_concept, scheduler_t> &&
		std::copy_constructible<std::remove_cvref_t<Sch>> &&
		std::equality_comparable<std::remove_cvref_t<Sch>> &&
		requires(Sch&& s) { { schedule(std::forward<Sch>(s)) } -> sender; };

	template <typename Derived>
	struct sender_adaptor_closure {};

	template <typename Sndr, typename Closure>
		requires sender<Sndr> &&
		         std::derived_from<std::remove_cvref_t<Closure>,
		             sender_adaptor_closure<std::remove_cvref_t<Closure>>>
	[[nodiscard]] constexpr auto operator|(Sndr&& s, Closure&& c) {
		return std::forward<Closure>(c)(std::forward<Sndr>(s));
	}

	template <typename C1, typename C2>
	struct piped_closure : sender_adaptor_closure<piped_closure<C1, C2>> {
		[[no_unique_address]] C1 first;
		[[no_unique_address]] C2 second;

		template <sender S>
		[[nodiscard]] constexpr auto operator()(S&& s) && {
			return std::move(second)(std::move(first)(std::forward<S>(s)));
		}
		template <sender S>
		[[nodiscard]] constexpr auto operator()(S&& s) const& {
			return second(first(std::forward<S>(s)));
		}
	};

	template <typename C1, typename C2>
		requires std::derived_from<std::remove_cvref_t<C1>, sender_adaptor_closure<std::remove_cvref_t<C1>>> &&
		         std::derived_from<std::remove_cvref_t<C2>, sender_adaptor_closure<std::remove_cvref_t<C2>>>
	[[nodiscard]] constexpr auto operator|(C1&& c1, C2&& c2) {
		return piped_closure<std::decay_t<C1>, std::decay_t<C2>>{
			{}, std::forward<C1>(c1), std::forward<C2>(c2)
		};
	}

	// =========================================================================
	// 5. Schedulers: inline_scheduler / run_loop / thread_pool_scheduler
	// =========================================================================

	// @brief 同步内联调度器。
	struct inline_scheduler {
		using scheduler_concept = scheduler_t;

		struct env_t {
			[[nodiscard]] constexpr inline_scheduler query(get_completion_scheduler_t<set_value_t>) const noexcept { return {}; }
		};

		template <typename R>
		struct op {
			using operation_state_concept = operation_state_t;
			[[no_unique_address]] R rcvr;
			void start() noexcept {
				if (get_stop_token(get_env(rcvr)).stop_requested()) set_stopped(std::move(rcvr));
				else set_value(std::move(rcvr));
			}
		};

		struct sender_impl {
			using sender_concept = sender_t;
			using completion_signatures = exec::completion_signatures<set_value_t(), set_stopped_t()>;
			[[nodiscard]] constexpr env_t get_env() const noexcept { return {}; }
			template <receiver R>
			constexpr op<std::decay_t<R>> connect(R&& r) const { return { std::forward<R>(r) }; }
		};

		[[nodiscard]] constexpr sender_impl schedule() const noexcept { return {}; }
		[[nodiscard]] constexpr forward_progress_guarantee query(get_forward_progress_guarantee_t) const noexcept {
			return forward_progress_guarantee::concurrent;
		}
		[[nodiscard]] constexpr bool operator==(const inline_scheduler&) const noexcept = default;
	};

	// @brief 零堆分配单线程运行循环（P2300 run_loop）：无锁 MPSC 侵入式栈 + atomic::wait。
	class run_loop {
		struct alignas(8) op_base {
			op_base* next{ nullptr };
			void (*execute)(op_base*) noexcept { nullptr };
		};

		static constexpr std::uintptr_t kFinished = 1;
		static constexpr std::uintptr_t kSleeping = 2;
		static constexpr std::uintptr_t kFlagMask = 3;

		std::atomic<std::uintptr_t> head_{ 0 };
		op_base* local_head_{ nullptr };

		void push_back(op_base* node) noexcept {
			std::uintptr_t h = head_.load(std::memory_order_relaxed);
			for (;;) {
				node->next = reinterpret_cast<op_base*>(h & ~kFlagMask);
				const std::uintptr_t next_h = reinterpret_cast<std::uintptr_t>(node) | (h & kFinished);
				if (head_.compare_exchange_weak(h, next_h, std::memory_order_release, std::memory_order_relaxed)) {
					if ((h & kSleeping) != 0) head_.notify_one();
					return;
				}
			}
		}

		op_base* pop_front() noexcept {
			if (local_head_ == nullptr) {
				std::uintptr_t h = head_.load(std::memory_order_acquire);
				for (;;) {
					if ((h & ~kFlagMask) != 0) {
						const std::uintptr_t desired = h & kFinished;
						if (head_.compare_exchange_weak(h, desired, std::memory_order_acquire, std::memory_order_relaxed)) {
							op_base* list = reinterpret_cast<op_base*>(h & ~kFlagMask);
							op_base* rev = nullptr;
							while (list) {
								op_base* nxt = list->next;
								list->next = rev;
								rev = list;
								list = nxt;
							}
							local_head_ = rev;
							break;
						}
						continue;
					}
					if ((h & kFinished) != 0) return nullptr;
					if (head_.compare_exchange_weak(h, kSleeping, std::memory_order_acquire, std::memory_order_relaxed)) {
						head_.wait(kSleeping, std::memory_order_acquire);
						h = head_.load(std::memory_order_acquire);
					}
				}
			}
			op_base* node = local_head_;
			local_head_ = node->next;
			node->next = nullptr;
			return node;
		}

	public:
		class scheduler_type {
			run_loop* loop_{ nullptr };
			friend class run_loop;
			explicit scheduler_type(run_loop* l) noexcept : loop_(l) {}

		public:
			using scheduler_concept = exec::scheduler_t;

			struct env_t {
				run_loop* loop;
				[[nodiscard]] scheduler_type query(get_completion_scheduler_t<set_value_t>) const noexcept {
					return scheduler_type(loop);
				}
			};

			template <typename R>
			struct op : op_base {
				using operation_state_concept = exec::operation_state_t;
				run_loop* loop;
				[[no_unique_address]] R rcvr;

				op(run_loop* l, R&& r) : loop(l), rcvr(std::move(r)) {
					execute = [](op_base* self) noexcept {
						auto* t = static_cast<op*>(self);
						if (get_stop_token(get_env(t->rcvr)).stop_requested()) set_stopped(std::move(t->rcvr));
						else set_value(std::move(t->rcvr));
					};
				}
				op(const op&) = delete;
				op& operator=(const op&) = delete;

				void start() noexcept {
					if (get_stop_token(get_env(rcvr)).stop_requested()) {
						set_stopped(std::move(rcvr));
						return;
					}
					loop->push_back(this);
				}
			};

			struct sender_type {
				using sender_concept = exec::sender_t;
				using completion_signatures = exec::completion_signatures<set_value_t(), set_stopped_t()>;
				run_loop* loop;
				[[nodiscard]] env_t get_env() const noexcept { return { loop }; }
				template <receiver R>
				op<std::decay_t<R>> connect(R&& r) const { return op<std::decay_t<R>>(loop, std::forward<R>(r)); }
			};

			scheduler_type() noexcept = default;
			[[nodiscard]] sender_type schedule() const noexcept { return { loop_ }; }
			[[nodiscard]] forward_progress_guarantee query(get_forward_progress_guarantee_t) const noexcept {
				return forward_progress_guarantee::parallel;
			}
			[[nodiscard]] bool operator==(const scheduler_type&) const noexcept = default;
		};

		run_loop() = default;
		run_loop(const run_loop&) = delete;
		run_loop& operator=(const run_loop&) = delete;
		[[nodiscard]] scheduler_type get_scheduler() noexcept { return scheduler_type(this); }
		void run() noexcept { while (op_base* op = pop_front()) op->execute(op); }
		void finish() noexcept {
			std::uintptr_t h = head_.load(std::memory_order_relaxed);
			for (;;) {
				const std::uintptr_t next_h = (h | kFinished) & ~kSleeping;
				if (head_.compare_exchange_weak(h, next_h, std::memory_order_release, std::memory_order_relaxed)) {
					if ((h & kSleeping) != 0) head_.notify_all();
					return;
				}
			}
		}
	};

	// @brief 适配 async::thread_pool 的 P2300 调度器。
	class thread_pool_scheduler {
		async::thread_pool* pool_{ nullptr };

	public:
		using scheduler_concept = scheduler_t;

		struct env_t {
			async::thread_pool* pool;
			[[nodiscard]] thread_pool_scheduler query(get_completion_scheduler_t<set_value_t>) const noexcept {
				return thread_pool_scheduler(pool);
			}
		};

		template <typename R>
		struct op {
			using operation_state_concept = operation_state_t;
			async::thread_pool* pool;
			[[no_unique_address]] R rcvr;

			void start() noexcept {
				if (get_stop_token(get_env(rcvr)).stop_requested()) {
					set_stopped(std::move(rcvr));
					return;
				}
				if (pool == nullptr || pool->stop_requested()) {
					set_error(std::move(rcvr), std::make_exception_ptr(std::runtime_error("thread_pool_scheduler: pool stopped")));
					return;
				}
				try {
					op* self = this;
					pool->enqueue_detach([self](std::stop_token pool_st) {
						if (pool_st.stop_requested() || get_stop_token(get_env(self->rcvr)).stop_requested()) {
							set_stopped(std::move(self->rcvr));
						} else {
							set_value(std::move(self->rcvr));
						}
					});
				} catch (...) {
					set_error(std::move(rcvr), std::current_exception());
				}
			}
		};

		struct sender_type {
			using sender_concept = sender_t;
			using completion_signatures = exec::completion_signatures<set_value_t(), set_error_t(std::exception_ptr), set_stopped_t()>;
			async::thread_pool* pool;
			[[nodiscard]] env_t get_env() const noexcept { return { pool }; }
			template <receiver R>
			op<std::decay_t<R>> connect(R&& r) const { return { pool, std::forward<R>(r) }; }
		};

		thread_pool_scheduler() noexcept = default;
		explicit thread_pool_scheduler(async::thread_pool* p) noexcept : pool_(p) {}
		[[nodiscard]] sender_type schedule() const noexcept { return { pool_ }; }
		[[nodiscard]] forward_progress_guarantee query(get_forward_progress_guarantee_t) const noexcept {
			return forward_progress_guarantee::parallel;
		}
		[[nodiscard]] bool operator==(const thread_pool_scheduler&) const noexcept = default;
	};

	[[nodiscard]] inline thread_pool_scheduler get_scheduler_for(async::thread_pool& pool) noexcept {
		return thread_pool_scheduler(&pool);
	}

	// =========================================================================
	// 6. Sender Factories: just / just_error / just_stopped / read_env
	// =========================================================================

	template <typename... Ts>
	struct just_sender {
		using sender_concept = sender_t;
		using completion_signatures = exec::completion_signatures<set_value_t(Ts...)>;
		std::tuple<Ts...> values;

		template <typename R>
		struct op {
			using operation_state_concept = operation_state_t;
			std::tuple<Ts...> values;
			[[no_unique_address]] R rcvr;
			void start() noexcept {
				std::apply([this](auto&&... vs) {
					set_value(std::move(rcvr), std::forward<decltype(vs)>(vs)...);
				}, std::move(values));
			}
		};
		template <receiver R> op<std::decay_t<R>> connect(R&& r) && { return { std::move(values), std::forward<R>(r) }; }
		template <receiver R> op<std::decay_t<R>> connect(R&& r) const& { return { values, std::forward<R>(r) }; }
	};
	template <typename... Ts>
	[[nodiscard]] constexpr auto just(Ts&&... ts) {
		return just_sender<std::decay_t<Ts>...>{ std::tuple<std::decay_t<Ts>...>(std::forward<Ts>(ts)...) };
	}

	template <typename E>
	struct just_error_sender {
		using sender_concept = sender_t;
		using completion_signatures = exec::completion_signatures<set_error_t(E)>;
		E error;

		template <typename R>
		struct op {
			using operation_state_concept = operation_state_t;
			E error;
			[[no_unique_address]] R rcvr;
			void start() noexcept { set_error(std::move(rcvr), std::move(error)); }
		};
		template <receiver R> op<std::decay_t<R>> connect(R&& r) && { return { std::move(error), std::forward<R>(r) }; }
		template <receiver R> op<std::decay_t<R>> connect(R&& r) const& { return { error, std::forward<R>(r) }; }
	};
	template <typename E>
	[[nodiscard]] constexpr auto just_error(E&& e) {
		return just_error_sender<std::decay_t<E>>{ std::forward<E>(e) };
	}

	struct just_stopped_sender {
		using sender_concept = sender_t;
		using completion_signatures = exec::completion_signatures<set_stopped_t()>;
		template <typename R>
		struct op {
			using operation_state_concept = operation_state_t;
			[[no_unique_address]] R rcvr;
			void start() noexcept { set_stopped(std::move(rcvr)); }
		};
		template <receiver R> constexpr op<std::decay_t<R>> connect(R&& r) const { return { std::forward<R>(r) }; }
	};
	[[nodiscard]] constexpr auto just_stopped() noexcept { return just_stopped_sender{}; }

	template <typename Query>
	struct read_env_sender {
		using sender_concept = sender_t;
		[[no_unique_address]] Query q;
		template <typename Env>
		static constexpr auto get_completion_signatures() noexcept {
			using Result = decltype(std::declval<Query>()(std::declval<const Env&>()));
			return completion_signatures<set_value_t(Result)>{};
		}
		template <typename R>
		struct op {
			using operation_state_concept = operation_state_t;
			[[no_unique_address]] Query q;
			[[no_unique_address]] R rcvr;
			void start() noexcept { set_value(std::move(rcvr), q(get_env(rcvr))); }
		};
		template <receiver R> constexpr op<std::decay_t<R>> connect(R&& r) const { return { q, std::forward<R>(r) }; }
	};
	template <typename Query>
	[[nodiscard]] constexpr auto read_env(Query q) noexcept { return read_env_sender<Query>{ q }; }

	// =========================================================================
	// 7. Adaptors: then / upon_error / upon_stopped
	// =========================================================================

	namespace detail {
		template <typename R, typename Fn, upon_channel Ch>
		struct upon_receiver {
			using receiver_concept = receiver_t;
			[[no_unique_address]] R rcvr;
			[[no_unique_address]] Fn fn;
			[[nodiscard]] constexpr auto get_env() const noexcept { return exec::get_env(rcvr); }

			template <typename... As>
			void set_value(As&&... as) noexcept {
				if constexpr (Ch == upon_channel::value) {
					try {
						if constexpr (std::is_void_v<std::invoke_result_t<Fn, As...>>) {
							std::invoke(std::move(fn), std::forward<As>(as)...);
							exec::set_value(std::move(rcvr));
						} else {
							exec::set_value(std::move(rcvr), std::invoke(std::move(fn), std::forward<As>(as)...));
						}
					} catch (...) { exec::set_error(std::move(rcvr), std::current_exception()); }
				} else { exec::set_value(std::move(rcvr), std::forward<As>(as)...); }
			}
			template <typename E>
			void set_error(E&& e) noexcept {
				if constexpr (Ch == upon_channel::error) {
					try {
						if constexpr (std::is_void_v<std::invoke_result_t<Fn, E>>) {
							std::invoke(std::move(fn), std::forward<E>(e));
							exec::set_value(std::move(rcvr));
						} else {
							exec::set_value(std::move(rcvr), std::invoke(std::move(fn), std::forward<E>(e)));
						}
					} catch (...) { exec::set_error(std::move(rcvr), std::current_exception()); }
				} else { exec::set_error(std::move(rcvr), std::forward<E>(e)); }
			}
			void set_stopped() noexcept {
				if constexpr (Ch == upon_channel::stopped) {
					try {
						if constexpr (std::is_void_v<std::invoke_result_t<Fn>>) {
							std::invoke(std::move(fn));
							exec::set_value(std::move(rcvr));
						} else {
							exec::set_value(std::move(rcvr), std::invoke(std::move(fn)));
						}
					} catch (...) { exec::set_error(std::move(rcvr), std::current_exception()); }
				} else { exec::set_stopped(std::move(rcvr)); }
			}
		};

		template <typename S, typename Fn, upon_channel Ch>
		struct upon_sender {
			using sender_concept = sender_t;
			S sndr;
			[[no_unique_address]] Fn fn;
			[[nodiscard]] constexpr auto get_env() const noexcept { return exec::get_env(sndr); }
			template <typename Env = empty_env>
			static constexpr auto get_completion_signatures() noexcept {
				return typename upon_map_all<completion_signatures_of_t<S, Env>, Fn, Ch>::type{};
			}
			template <receiver R> auto connect(R&& r) && {
				return exec::connect(std::move(sndr), upon_receiver<std::decay_t<R>, Fn, Ch>{ std::forward<R>(r), std::move(fn) });
			}
			template <receiver R> auto connect(R&& r) const& {
				return exec::connect(sndr, upon_receiver<std::decay_t<R>, Fn, Ch>{ std::forward<R>(r), fn });
			}
		};

		template <typename Fn, upon_channel Ch>
		struct upon_closure : sender_adaptor_closure<upon_closure<Fn, Ch>> {
			[[no_unique_address]] Fn fn;
			template <sender S> [[nodiscard]] constexpr auto operator()(S&& s) && {
				return upon_sender<std::decay_t<S>, Fn, Ch>{ std::forward<S>(s), std::move(fn) };
			}
			template <sender S> [[nodiscard]] constexpr auto operator()(S&& s) const& {
				return upon_sender<std::decay_t<S>, Fn, Ch>{ std::forward<S>(s), fn };
			}
		};
	}

	template <sender S, typename Fn> [[nodiscard]] constexpr auto then(S&& s, Fn&& fn) {
		return detail::upon_sender<std::decay_t<S>, std::decay_t<Fn>, detail::upon_channel::value>{ std::forward<S>(s), std::forward<Fn>(fn) };
	}
	template <typename Fn> [[nodiscard]] constexpr auto then(Fn&& fn) {
		return detail::upon_closure<std::decay_t<Fn>, detail::upon_channel::value>{ {}, std::forward<Fn>(fn) };
	}
	template <sender S, typename Fn> [[nodiscard]] constexpr auto upon_error(S&& s, Fn&& fn) {
		return detail::upon_sender<std::decay_t<S>, std::decay_t<Fn>, detail::upon_channel::error>{ std::forward<S>(s), std::forward<Fn>(fn) };
	}
	template <typename Fn> [[nodiscard]] constexpr auto upon_error(Fn&& fn) {
		return detail::upon_closure<std::decay_t<Fn>, detail::upon_channel::error>{ {}, std::forward<Fn>(fn) };
	}
	template <sender S, typename Fn> [[nodiscard]] constexpr auto upon_stopped(S&& s, Fn&& fn) {
		return detail::upon_sender<std::decay_t<S>, std::decay_t<Fn>, detail::upon_channel::stopped>{ std::forward<S>(s), std::forward<Fn>(fn) };
	}
	template <typename Fn> [[nodiscard]] constexpr auto upon_stopped(Fn&& fn) {
		return detail::upon_closure<std::decay_t<Fn>, detail::upon_channel::stopped>{ {}, std::forward<Fn>(fn) };
	}

	// =========================================================================
	// 8. Adaptors: let_value / let_error / let_stopped
	// =========================================================================

	namespace detail {
		template <typename Sig, typename Fn, typename Env, upon_channel Ch>
		struct let_sig_map { using type = completion_signatures<Sig>; };
		template <typename... As, typename Fn, typename Env>
		struct let_sig_map<set_value_t(As...), Fn, Env, upon_channel::value> {
			using type = merge_completion_signatures_t<
				completion_signatures_of_t<std::invoke_result_t<Fn, As...>, Env>,
				completion_signatures<set_error_t(std::exception_ptr)>>;
		};
		template <typename E, typename Fn, typename Env>
		struct let_sig_map<set_error_t(E), Fn, Env, upon_channel::error> {
			using type = merge_completion_signatures_t<
				completion_signatures_of_t<std::invoke_result_t<Fn, E>, Env>,
				completion_signatures<set_error_t(std::exception_ptr)>>;
		};
		template <typename Fn, typename Env>
		struct let_sig_map<set_stopped_t(), Fn, Env, upon_channel::stopped> {
			using type = merge_completion_signatures_t<
				completion_signatures_of_t<std::invoke_result_t<Fn>, Env>,
				completion_signatures<set_error_t(std::exception_ptr)>>;
		};

		template <typename Sigs, typename Fn, typename Env, upon_channel Ch> struct let_map_all;
		template <typename... Sigs, typename Fn, typename Env, upon_channel Ch>
		struct let_map_all<completion_signatures<Sigs...>, Fn, Env, Ch> {
			using type = typename merge_sigs<typename let_sig_map<Sigs, Fn, Env, Ch>::type...>::type;
		};

		template <typename Sig, typename Fn, typename InnerRcvr, upon_channel Ch>
		struct let_inner_op_for { using type = type_list<>; };
		template <typename... As, typename Fn, typename InnerRcvr>
		struct let_inner_op_for<set_value_t(As...), Fn, InnerRcvr, upon_channel::value> {
			using type = type_list<connect_result_t<std::invoke_result_t<Fn, As...>, InnerRcvr>>;
		};
		template <typename E, typename Fn, typename InnerRcvr>
		struct let_inner_op_for<set_error_t(E), Fn, InnerRcvr, upon_channel::error> {
			using type = type_list<connect_result_t<std::invoke_result_t<Fn, E>, InnerRcvr>>;
		};
		template <typename Fn, typename InnerRcvr>
		struct let_inner_op_for<set_stopped_t(), Fn, InnerRcvr, upon_channel::stopped> {
			using type = type_list<connect_result_t<std::invoke_result_t<Fn>, InnerRcvr>>;
		};

		template <typename Sigs, typename Fn, typename InnerRcvr, upon_channel Ch> struct let_inner_variant;
		template <typename... Sigs, typename Fn, typename InnerRcvr, upon_channel Ch>
		struct let_inner_variant<completion_signatures<Sigs...>, Fn, InnerRcvr, Ch> {
			using all = typename concat_lists<type_list<std::monostate>, typename let_inner_op_for<Sigs, Fn, InnerRcvr, Ch>::type...>::type;
			using uniq = typename unique_list<all>::type;
			using type = typename apply_list<uniq, std::variant>::type;
		};

		template <typename S, typename Fn, upon_channel Ch>
		struct let_sender {
			using sender_concept = sender_t;
			S sndr;
			[[no_unique_address]] Fn fn;

			template <typename R>
			struct op {
				using operation_state_concept = operation_state_t;
				using env_t = decltype(exec::get_env(std::declval<const R&>()));

				struct inner_rcvr {
					using receiver_concept = receiver_t;
					op* self;
					[[nodiscard]] env_t get_env() const noexcept { return exec::get_env(self->rcvr); }
					template <typename... As> void set_value(As&&... as) noexcept { exec::set_value(std::move(self->rcvr), std::forward<As>(as)...); }
					template <typename E> void set_error(E&& e) noexcept { exec::set_error(std::move(self->rcvr), std::forward<E>(e)); }
					void set_stopped() noexcept { exec::set_stopped(std::move(self->rcvr)); }
				};

				struct outer_rcvr {
					using receiver_concept = receiver_t;
					op* self;
					[[nodiscard]] env_t get_env() const noexcept { return exec::get_env(self->rcvr); }

					template <typename Next>
					void run_next(Next&& next) noexcept {
						using op_t = connect_result_t<Next, inner_rcvr>;
						auto& inner = self->inner_op.template emplace<op_t>(exec::connect(std::forward<Next>(next), inner_rcvr{ self }));
						exec::start(inner);
					}

					template <typename... As> void set_value(As&&... as) noexcept {
						if constexpr (Ch == upon_channel::value) {
							try { run_next(std::invoke(std::move(self->fn), std::forward<As>(as)...)); }
							catch (...) { exec::set_error(std::move(self->rcvr), std::current_exception()); }
						} else { exec::set_value(std::move(self->rcvr), std::forward<As>(as)...); }
					}
					template <typename E> void set_error(E&& e) noexcept {
						if constexpr (Ch == upon_channel::error) {
							try { run_next(std::invoke(std::move(self->fn), std::forward<E>(e))); }
							catch (...) { exec::set_error(std::move(self->rcvr), std::current_exception()); }
						} else { exec::set_error(std::move(self->rcvr), std::forward<E>(e)); }
					}
					void set_stopped() noexcept {
						if constexpr (Ch == upon_channel::stopped) {
							try { run_next(std::invoke(std::move(self->fn))); }
							catch (...) { exec::set_error(std::move(self->rcvr), std::current_exception()); }
						} else { exec::set_stopped(std::move(self->rcvr)); }
					}
				};

				using inner_variant_t = typename let_inner_variant<completion_signatures_of_t<S, env_t>, Fn, inner_rcvr, Ch>::type;

				[[no_unique_address]] R rcvr;
				[[no_unique_address]] Fn fn;
				inner_variant_t inner_op{};
				connect_result_t<S, outer_rcvr> outer_op;

				op(S&& s, Fn&& f, R&& r)
					: rcvr(std::move(r)), fn(std::move(f)), outer_op(exec::connect(std::move(s), outer_rcvr{ this })) {}
				op(const op&) = delete;
				op& operator=(const op&) = delete;
				void start() noexcept { exec::start(outer_op); }
			};

			template <typename Env = empty_env>
			static constexpr auto get_completion_signatures() noexcept {
				return typename let_map_all<completion_signatures_of_t<S, Env>, Fn, Env, Ch>::type{};
			}
			template <receiver R> auto connect(R&& r) && { return op<std::decay_t<R>>(std::move(sndr), std::move(fn), std::forward<R>(r)); }
			template <receiver R> auto connect(R&& r) const& { return op<std::decay_t<R>>(S(sndr), Fn(fn), std::forward<R>(r)); }
		};

		template <typename Fn, upon_channel Ch>
		struct let_closure : sender_adaptor_closure<let_closure<Fn, Ch>> {
			[[no_unique_address]] Fn fn;
			template <sender S> [[nodiscard]] constexpr auto operator()(S&& s) && {
				return let_sender<std::decay_t<S>, Fn, Ch>{ std::forward<S>(s), std::move(fn) };
			}
			template <sender S> [[nodiscard]] constexpr auto operator()(S&& s) const& {
				return let_sender<std::decay_t<S>, Fn, Ch>{ std::forward<S>(s), fn };
			}
		};
	}

	template <sender S, typename Fn> [[nodiscard]] constexpr auto let_value(S&& s, Fn&& fn) {
		return detail::let_sender<std::decay_t<S>, std::decay_t<Fn>, detail::upon_channel::value>{ std::forward<S>(s), std::forward<Fn>(fn) };
	}
	template <typename Fn> [[nodiscard]] constexpr auto let_value(Fn&& fn) {
		return detail::let_closure<std::decay_t<Fn>, detail::upon_channel::value>{ {}, std::forward<Fn>(fn) };
	}
	template <sender S, typename Fn> [[nodiscard]] constexpr auto let_error(S&& s, Fn&& fn) {
		return detail::let_sender<std::decay_t<S>, std::decay_t<Fn>, detail::upon_channel::error>{ std::forward<S>(s), std::forward<Fn>(fn) };
	}
	template <typename Fn> [[nodiscard]] constexpr auto let_error(Fn&& fn) {
		return detail::let_closure<std::decay_t<Fn>, detail::upon_channel::error>{ {}, std::forward<Fn>(fn) };
	}
	template <sender S, typename Fn> [[nodiscard]] constexpr auto let_stopped(S&& s, Fn&& fn) {
		return detail::let_sender<std::decay_t<S>, std::decay_t<Fn>, detail::upon_channel::stopped>{ std::forward<S>(s), std::forward<Fn>(fn) };
	}
	template <typename Fn> [[nodiscard]] constexpr auto let_stopped(Fn&& fn) {
		return detail::let_closure<std::decay_t<Fn>, detail::upon_channel::stopped>{ {}, std::forward<Fn>(fn) };
	}

	// =========================================================================
	// 9. Adaptors: starts_on / continues_on / schedule_from / on
	// =========================================================================

	template <scheduler Sch, sender S>
	[[nodiscard]] constexpr auto starts_on(Sch&& sch, S&& s) {
		return let_value(schedule(std::forward<Sch>(sch)),
			[s = std::forward<S>(s)]() mutable { return std::move(s); });
	}

	namespace detail {
		template <typename S, typename Sch>
		struct continues_on_sender {
			using sender_concept = sender_t;
			S sndr;
			Sch sch;

			struct env_t {
				Sch sch;
				[[nodiscard]] constexpr Sch query(get_completion_scheduler_t<set_value_t>) const noexcept { return sch; }
			};
			[[nodiscard]] constexpr env_t get_env() const noexcept { return { sch }; }

			template <typename Env = empty_env>
			static constexpr auto get_completion_signatures() noexcept {
				return merge_completion_signatures_t<
					completion_signatures_of_t<S, Env>,
					completion_signatures<set_error_t(std::exception_ptr), set_stopped_t()>>{};
			}

			template <typename R>
			struct op {
				using operation_state_concept = operation_state_t;
				using env_t = decltype(exec::get_env(std::declval<const R&>()));
				using sigs_t = completion_signatures_of_t<S, env_t>;
				using payload_t = typename nonempty_value_variant<sigs_t, std::tuple>::type;
				using error_t = typename nonempty_error_variant<sigs_t>::type;

				enum class kind : std::uint8_t { none, value, error, stopped };

				struct sched_rcvr {
					using receiver_concept = receiver_t;
					op* self;
					[[nodiscard]] env_t get_env() const noexcept { return exec::get_env(self->rcvr); }
					void set_value() noexcept {
						switch (self->ch) {
						case kind::value:
							std::visit([this](auto&& item) {
								if constexpr (!std::same_as<std::decay_t<decltype(item)>, std::monostate>) {
									std::apply([this](auto&&... vs) {
										exec::set_value(std::move(self->rcvr), std::forward<decltype(vs)>(vs)...);
									}, std::move(item));
								}
							}, std::move(self->values));
							break;
						case kind::error:
							std::visit([this](auto&& e) {
								if constexpr (!std::same_as<std::decay_t<decltype(e)>, std::monostate>) {
									exec::set_error(std::move(self->rcvr), std::forward<decltype(e)>(e));
								}
							}, std::move(self->errors));
							break;
						default:
							exec::set_stopped(std::move(self->rcvr));
							break;
						}
					}
					template <typename E> void set_error(E&& e) noexcept { exec::set_error(std::move(self->rcvr), std::forward<E>(e)); }
					void set_stopped() noexcept { exec::set_stopped(std::move(self->rcvr)); }
				};

				struct src_rcvr {
					using receiver_concept = receiver_t;
					op* self;
					[[nodiscard]] env_t get_env() const noexcept { return exec::get_env(self->rcvr); }
					template <typename... As> void set_value(As&&... as) noexcept {
						try {
							self->values.template emplace<std::tuple<std::decay_t<As>...>>(std::forward<As>(as)...);
							self->ch = kind::value;
							exec::start(self->sched_op);
						} catch (...) { exec::set_error(std::move(self->rcvr), std::current_exception()); }
					}
					template <typename E> void set_error(E&& e) noexcept {
						try {
							self->errors.template emplace<std::decay_t<E>>(std::forward<E>(e));
							self->ch = kind::error;
							exec::start(self->sched_op);
						} catch (...) { exec::set_error(std::move(self->rcvr), std::current_exception()); }
					}
					void set_stopped() noexcept {
						self->ch = kind::stopped;
						exec::start(self->sched_op);
					}
				};

				[[no_unique_address]] R rcvr;
				kind ch{ kind::none };
				payload_t values{};
				error_t errors{};
				connect_result_t<schedule_result_t<Sch>, sched_rcvr> sched_op;
				connect_result_t<S, src_rcvr> src_op;

				op(S&& s, Sch sc, R&& r)
					: rcvr(std::move(r)),
					  sched_op(exec::connect(exec::schedule(sc), sched_rcvr{ this })),
					  src_op(exec::connect(std::move(s), src_rcvr{ this })) {}
				op(const op&) = delete;
				op& operator=(const op&) = delete;
				void start() noexcept { exec::start(src_op); }
			};

			template <receiver R> auto connect(R&& r) && { return op<std::decay_t<R>>(std::move(sndr), sch, std::forward<R>(r)); }
			template <receiver R> auto connect(R&& r) const& { return op<std::decay_t<R>>(S(sndr), sch, std::forward<R>(r)); }
		};

		template <typename Sch>
		struct continues_on_closure : sender_adaptor_closure<continues_on_closure<Sch>> {
			Sch sch;
			template <sender S> [[nodiscard]] constexpr auto operator()(S&& s) const {
				return continues_on_sender<std::decay_t<S>, Sch>{ std::forward<S>(s), sch };
			}
		};
	}

	template <sender S, scheduler Sch> [[nodiscard]] constexpr auto continues_on(S&& s, Sch sch) {
		return detail::continues_on_sender<std::decay_t<S>, Sch>{ std::forward<S>(s), sch };
	}
	template <scheduler Sch> [[nodiscard]] constexpr auto continues_on(Sch sch) {
		return detail::continues_on_closure<Sch>{ {}, sch };
	}
	template <scheduler Sch, sender S> [[nodiscard]] constexpr auto schedule_from(Sch sch, S&& s) {
		return continues_on(std::forward<S>(s), sch);
	}
	template <scheduler Sch, sender S> [[nodiscard]] constexpr auto on(Sch sch, S&& s) {
		return starts_on(sch, std::forward<S>(s));
	}

	// =========================================================================
	// 10. Adaptors: bulk / into_variant / stopped_as_optional / stopped_as_error
	// =========================================================================

	namespace detail {
		template <typename S, typename Shape, typename Fn>
		struct bulk_sender {
			using sender_concept = sender_t;
			S sndr;
			Shape shape;
			[[no_unique_address]] Fn fn;

			template <typename Env = empty_env>
			static constexpr auto get_completion_signatures() noexcept {
				return merge_completion_signatures_t<completion_signatures_of_t<S, Env>,
					completion_signatures<set_error_t(std::exception_ptr)>>{};
			}

			template <typename R>
			struct rcvr_impl {
				using receiver_concept = receiver_t;
				[[no_unique_address]] R rcvr;
				Shape shape;
				[[no_unique_address]] Fn fn;
				[[nodiscard]] auto get_env() const noexcept { return exec::get_env(rcvr); }
				template <typename... As> void set_value(As&&... as) noexcept {
					try {
						for (Shape i = 0; i < shape; ++i) std::invoke(fn, i, as...);
						exec::set_value(std::move(rcvr), std::forward<As>(as)...);
					} catch (...) { exec::set_error(std::move(rcvr), std::current_exception()); }
				}
				template <typename E> void set_error(E&& e) noexcept { exec::set_error(std::move(rcvr), std::forward<E>(e)); }
				void set_stopped() noexcept { exec::set_stopped(std::move(rcvr)); }
			};

			template <receiver R> auto connect(R&& r) && {
				return exec::connect(std::move(sndr), rcvr_impl<std::decay_t<R>>{ std::forward<R>(r), shape, std::move(fn) });
			}
			template <receiver R> auto connect(R&& r) const& {
				return exec::connect(sndr, rcvr_impl<std::decay_t<R>>{ std::forward<R>(r), shape, fn });
			}
		};

		template <typename Shape, typename Fn>
		struct bulk_closure : sender_adaptor_closure<bulk_closure<Shape, Fn>> {
			Shape shape;
			[[no_unique_address]] Fn fn;
			template <sender S> [[nodiscard]] constexpr auto operator()(S&& s) && {
				return bulk_sender<std::decay_t<S>, Shape, Fn>{ std::forward<S>(s), shape, std::move(fn) };
			}
			template <sender S> [[nodiscard]] constexpr auto operator()(S&& s) const& {
				return bulk_sender<std::decay_t<S>, Shape, Fn>{ std::forward<S>(s), shape, fn };
			}
		};

		template <typename S>
		struct into_variant_sender {
			using sender_concept = sender_t;
			S sndr;

			template <typename Env = empty_env>
			static constexpr auto get_completion_signatures() noexcept {
				using V = typename nonempty_value_variant<completion_signatures_of_t<S, Env>, std::tuple>::type;
				return merge_completion_signatures_t<
					completion_signatures<set_value_t(V), set_error_t(std::exception_ptr)>,
					transform_completion_signatures<S, Env, completion_signatures<>, empty_value_sigs_t>>{};
			}

			template <typename R>
			struct rcvr_impl {
				using receiver_concept = receiver_t;
				[[no_unique_address]] R rcvr;
				using V = typename nonempty_value_variant<
					completion_signatures_of_t<S, decltype(exec::get_env(std::declval<const R&>()))>, std::tuple>::type;
				[[nodiscard]] auto get_env() const noexcept { return exec::get_env(rcvr); }
				template <typename... As> void set_value(As&&... as) noexcept {
					try { exec::set_value(std::move(rcvr), V(std::tuple<std::decay_t<As>...>(std::forward<As>(as)...))); }
					catch (...) { exec::set_error(std::move(rcvr), std::current_exception()); }
				}
				template <typename E> void set_error(E&& e) noexcept { exec::set_error(std::move(rcvr), std::forward<E>(e)); }
				void set_stopped() noexcept { exec::set_stopped(std::move(rcvr)); }
			};

			template <receiver R> auto connect(R&& r) && { return exec::connect(std::move(sndr), rcvr_impl<std::decay_t<R>>{ std::forward<R>(r) }); }
			template <receiver R> auto connect(R&& r) const& { return exec::connect(sndr, rcvr_impl<std::decay_t<R>>{ std::forward<R>(r) }); }
		};

		struct into_variant_closure : sender_adaptor_closure<into_variant_closure> {
			template <sender S> [[nodiscard]] constexpr auto operator()(S&& s) const {
				return into_variant_sender<std::decay_t<S>>{ std::forward<S>(s) };
			}
		};

		template <typename S>
		struct stopped_as_optional_sender {
			using sender_concept = sender_t;
			S sndr;

			template <typename Env = empty_env>
			static constexpr auto get_completion_signatures() noexcept {
				using Tup = typename first_value_tuple<completion_signatures_of_t<S, Env>>::type;
				using Value = std::conditional_t<std::tuple_size_v<Tup> == 1,
					std::tuple_element_t<0, std::conditional_t<std::tuple_size_v<Tup> == 0, std::tuple<std::monostate>, Tup>>,
					Tup>;
				return transform_completion_signatures<S, Env,
					completion_signatures<set_value_t(std::optional<std::decay_t<Value>>)>,
					empty_value_sigs_t, completion_signatures, completion_signatures<>>{};
			}

			template <typename R>
			struct rcvr_impl {
				using receiver_concept = receiver_t;
				[[no_unique_address]] R rcvr;
				using Env = decltype(exec::get_env(std::declval<const R&>()));
				using Tup = typename first_value_tuple<completion_signatures_of_t<S, Env>>::type;
				using Opt = std::optional<std::conditional_t<std::tuple_size_v<Tup> == 1,
					std::decay_t<std::tuple_element_t<0, std::conditional_t<std::tuple_size_v<Tup> == 0, std::tuple<std::monostate>, Tup>>>,
					std::decay_t<Tup>>>;

				[[nodiscard]] auto get_env() const noexcept { return exec::get_env(rcvr); }
				template <typename... As> void set_value(As&&... as) noexcept {
					if constexpr (sizeof...(As) == 1) exec::set_value(std::move(rcvr), Opt(std::forward<As>(as)...));
					else exec::set_value(std::move(rcvr), Opt(std::in_place, std::forward<As>(as)...));
				}
				template <typename E> void set_error(E&& e) noexcept { exec::set_error(std::move(rcvr), std::forward<E>(e)); }
				void set_stopped() noexcept { exec::set_value(std::move(rcvr), Opt{ std::nullopt }); }
			};

			template <receiver R> auto connect(R&& r) && { return exec::connect(std::move(sndr), rcvr_impl<std::decay_t<R>>{ std::forward<R>(r) }); }
			template <receiver R> auto connect(R&& r) const& { return exec::connect(sndr, rcvr_impl<std::decay_t<R>>{ std::forward<R>(r) }); }
		};

		struct stopped_as_optional_closure : sender_adaptor_closure<stopped_as_optional_closure> {
			template <sender S> [[nodiscard]] constexpr auto operator()(S&& s) const {
				return stopped_as_optional_sender<std::decay_t<S>>{ std::forward<S>(s) };
			}
		};

		template <typename S, typename E>
		struct stopped_as_error_sender {
			using sender_concept = sender_t;
			S sndr;
			E err;

			template <typename Env = empty_env>
			static constexpr auto get_completion_signatures() noexcept {
				return transform_completion_signatures<S, Env,
					completion_signatures<set_error_t(E)>,
					completion_signatures, completion_signatures, completion_signatures<>>{};
			}

			template <typename R>
			struct rcvr_impl {
				using receiver_concept = receiver_t;
				[[no_unique_address]] R rcvr;
				E err;
				[[nodiscard]] auto get_env() const noexcept { return exec::get_env(rcvr); }
				template <typename... As> void set_value(As&&... as) noexcept { exec::set_value(std::move(rcvr), std::forward<As>(as)...); }
				template <typename Er> void set_error(Er&& e) noexcept { exec::set_error(std::move(rcvr), std::forward<Er>(e)); }
				void set_stopped() noexcept { exec::set_error(std::move(rcvr), std::move(err)); }
			};

			template <receiver R> auto connect(R&& r) && { return exec::connect(std::move(sndr), rcvr_impl<std::decay_t<R>>{ std::forward<R>(r), std::move(err) }); }
			template <receiver R> auto connect(R&& r) const& { return exec::connect(sndr, rcvr_impl<std::decay_t<R>>{ std::forward<R>(r), err }); }
		};

		template <typename E>
		struct stopped_as_error_closure : sender_adaptor_closure<stopped_as_error_closure<E>> {
			E err;
			template <sender S> [[nodiscard]] constexpr auto operator()(S&& s) && {
				return stopped_as_error_sender<std::decay_t<S>, E>{ std::forward<S>(s), std::move(err) };
			}
			template <sender S> [[nodiscard]] constexpr auto operator()(S&& s) const& {
				return stopped_as_error_sender<std::decay_t<S>, E>{ std::forward<S>(s), err };
			}
		};
	}

	template <sender S, std::integral Shape, typename Fn> [[nodiscard]] constexpr auto bulk(S&& s, Shape shape, Fn&& fn) {
		return detail::bulk_sender<std::decay_t<S>, Shape, std::decay_t<Fn>>{ std::forward<S>(s), shape, std::forward<Fn>(fn) };
	}
	template <std::integral Shape, typename Fn> [[nodiscard]] constexpr auto bulk(Shape shape, Fn&& fn) {
		return detail::bulk_closure<Shape, std::decay_t<Fn>>{ {}, shape, std::forward<Fn>(fn) };
	}
	template <sender S> [[nodiscard]] constexpr auto into_variant(S&& s) {
		return detail::into_variant_sender<std::decay_t<S>>{ std::forward<S>(s) };
	}
	[[nodiscard]] constexpr auto into_variant() noexcept { return detail::into_variant_closure{}; }
	template <sender S> [[nodiscard]] constexpr auto stopped_as_optional(S&& s) {
		return detail::stopped_as_optional_sender<std::decay_t<S>>{ std::forward<S>(s) };
	}
	[[nodiscard]] constexpr auto stopped_as_optional() noexcept { return detail::stopped_as_optional_closure{}; }
	template <sender S, typename E> [[nodiscard]] constexpr auto stopped_as_error(S&& s, E&& e) {
		return detail::stopped_as_error_sender<std::decay_t<S>, std::decay_t<E>>{ std::forward<S>(s), std::forward<E>(e) };
	}
	template <typename E> [[nodiscard]] constexpr auto stopped_as_error(E&& e) {
		return detail::stopped_as_error_closure<std::decay_t<E>>{ {}, std::forward<E>(e) };
	}

	// =========================================================================
	// 11. when_all / when_all_with_variant / split
	// =========================================================================

	namespace detail {
		struct stop_forwarder {
			inplace_stop_source* target;
			void operator()() const noexcept { target->request_stop(); }
		};

		template <typename ValTuple, typename ErrSigs> struct unpack_val_sig;
		template <typename... Ts, typename... Errs>
		struct unpack_val_sig<std::tuple<Ts...>, completion_signatures<Errs...>> {
			using type = completion_signatures<set_value_t(Ts...), Errs...>;
		};

		template <typename... Sndrs>
		struct when_all_sender {
			using sender_concept = sender_t;
			std::tuple<Sndrs...> sndrs;

			template <typename Env = empty_env>
			static constexpr auto get_completion_signatures() noexcept {
				using merged_errs = merge_completion_signatures_t<
					completion_signatures<set_error_t(std::exception_ptr), set_stopped_t()>,
					error_types_of_t<Sndrs, Env, completion_signatures>...>;
				using val_tuple = decltype(std::tuple_cat(std::declval<typename first_value_tuple<completion_signatures_of_t<Sndrs, Env>>::type>()...));
				return typename unpack_val_sig<val_tuple, merged_errs>::type{};
			}

			template <typename R>
			struct op {
				using operation_state_concept = operation_state_t;
				using env_t = decltype(exec::get_env(std::declval<const R&>()));
				using parent_token_t = decltype(get_stop_token(std::declval<const env_t&>()));
				using stop_cb_t = typename parent_token_t::template callback_type<stop_forwarder>;

				struct child_env {
					const env_t* parent;
					const inplace_stop_source* src;
					[[nodiscard]] inplace_stop_token query(get_stop_token_t) const noexcept { return src->get_token(); }
					template <typename Q>
						requires requires(const env_t& e, Q q) { e.query(q); }
					[[nodiscard]] decltype(auto) query(Q q) const noexcept { return parent->query(q); }
				};

				template <std::size_t I>
				struct child_rcvr {
					using receiver_concept = receiver_t;
					op* self;
					[[nodiscard]] child_env get_env() const noexcept { return { &self->penv, &self->stop_src }; }
					template <typename... As> void set_value(As&&... as) noexcept {
						try { std::get<I>(self->values).emplace(std::forward<As>(as)...); }
						catch (...) { self->record_error(std::current_exception()); }
						self->arrive();
					}
					template <typename E> void set_error(E&& e) noexcept {
						self->record_error(std::forward<E>(e));
						self->arrive();
					}
					void set_stopped() noexcept {
						self->record_stopped();
						self->arrive();
					}
				};

				template <typename E>
				void record_error(E&& e) noexcept {
					bool exp = false;
					if (has_failure.compare_exchange_strong(exp, true, std::memory_order_acq_rel)) {
						try {
							if constexpr (std::same_as<std::decay_t<E>, std::exception_ptr>) error = std::forward<E>(e);
							else error = std::make_exception_ptr(std::forward<E>(e));
						} catch (...) { error = std::current_exception(); }
						stop_src.request_stop();
					}
				}
				void record_stopped() noexcept {
					bool exp = false;
					if (has_failure.compare_exchange_strong(exp, true, std::memory_order_acq_rel)) {
						stopped = true;
						stop_src.request_stop();
					}
				}
				void arrive() noexcept {
					if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
						stop_cb.reset();
						if (has_failure.load(std::memory_order_acquire)) {
							if (stopped) exec::set_stopped(std::move(rcvr));
							else exec::set_error(std::move(rcvr), std::move(error));
						} else {
							auto all = std::apply([](auto&... opts) { return std::tuple_cat(std::move(*opts)...); }, values);
							std::apply([this](auto&&... vs) {
								exec::set_value(std::move(rcvr), std::forward<decltype(vs)>(vs)...);
							}, std::move(all));
						}
					}
				}

				using values_tuple_t = std::tuple<std::optional<typename first_value_tuple<completion_signatures_of_t<Sndrs, env_t>>::type>...>;
				template <std::size_t... Is>
				static auto make_ops_type(std::index_sequence<Is...>) -> std::tuple<connect_result_t<Sndrs, child_rcvr<Is>>...>;
				using ops_tuple_t = decltype(make_ops_type(std::index_sequence_for<Sndrs...>{}));

				[[no_unique_address]] R rcvr;
				env_t penv;
				inplace_stop_source stop_src{};
				std::optional<stop_cb_t> stop_cb{};
				std::atomic<std::size_t> remaining{ sizeof...(Sndrs) };
				std::atomic<bool> has_failure{ false };
				bool stopped{ false };
				std::exception_ptr error{};
				values_tuple_t values{};
				ops_tuple_t child_ops;

				template <std::size_t... Is>
				op(std::tuple<Sndrs...>&& ss, R&& r, std::index_sequence<Is...>)
					: rcvr(std::move(r)), penv(exec::get_env(rcvr)),
					  child_ops(exec::connect(std::get<Is>(std::move(ss)), child_rcvr<Is>{ this })...) {}
				op(const op&) = delete;
				op& operator=(const op&) = delete;

				void start() noexcept {
					stop_cb.emplace(get_stop_token(penv), stop_forwarder{ &stop_src });
					if (stop_src.stop_requested()) {
						stop_cb.reset();
						exec::set_stopped(std::move(rcvr));
						return;
					}
					std::apply([](auto&... c) { (exec::start(c), ...); }, child_ops);
				}
			};

			template <receiver R> auto connect(R&& r) && {
				return op<std::decay_t<R>>(std::move(sndrs), std::forward<R>(r), std::index_sequence_for<Sndrs...>{});
			}
			template <receiver R> auto connect(R&& r) const& {
				return op<std::decay_t<R>>(std::tuple<Sndrs...>(sndrs), std::forward<R>(r), std::index_sequence_for<Sndrs...>{});
			}
		};

		template <typename Tuple> struct split_value_sigs;
		template <typename... Ts> struct split_value_sigs<std::tuple<Ts...>> {
			using type = completion_signatures<set_value_t(Ts...), set_error_t(std::exception_ptr), set_stopped_t()>;
		};

		// @brief 共享惰性状态：引用计数归零即就地 delete（无延迟回收）。
		template <typename S>
		struct split_shared_state {
			using val_t = typename first_value_tuple<completion_signatures_of_t<S, empty_env>>::type;
			enum class status : std::uint8_t { value, error, stopped };
			struct waiter_base { waiter_base* next{ nullptr }; void (*notify)(waiter_base*) noexcept { nullptr }; };
			static constexpr std::uintptr_t kIdle = 0;
			static constexpr std::uintptr_t kDone = 2;

			struct internal_rcvr {
				using receiver_concept = receiver_t;
				split_shared_state* self;
				struct env_t {
					const inplace_stop_source* src;
					[[nodiscard]] inplace_stop_token query(get_stop_token_t) const noexcept { return src->get_token(); }
				};
				[[nodiscard]] env_t get_env() const noexcept { return { &self->stop_src }; }
				template <typename... As> void set_value(As&&... as) noexcept {
					try { self->value.emplace(std::forward<As>(as)...); self->st = status::value; }
					catch (...) { self->error = std::current_exception(); self->st = status::error; }
					self->finish();
				}
				template <typename E> void set_error(E&& e) noexcept {
					if constexpr (std::same_as<std::decay_t<E>, std::exception_ptr>) self->error = std::forward<E>(e);
					else self->error = std::make_exception_ptr(std::forward<E>(e));
					self->st = status::error;
					self->finish();
				}
				void set_stopped() noexcept { self->st = status::stopped; self->finish(); }
			};

			std::atomic<std::size_t> refs{ 1 };
			std::atomic<std::uintptr_t> word{ kIdle };
			inplace_stop_source stop_src{};
			status st{ status::stopped };
			std::optional<val_t> value{};
			std::exception_ptr error{};
			connect_result_t<S, internal_rcvr> inner_op;

			explicit split_shared_state(S&& s) : inner_op(exec::connect(std::move(s), internal_rcvr{ this })) {}
			void add_ref() noexcept { refs.fetch_add(1, std::memory_order_relaxed); }
			void release() noexcept { if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this; }

			void finish() noexcept {
				std::uintptr_t w = word.load(std::memory_order_acquire);
				waiter_base* list = nullptr;
				for (;;) {
					list = (w > kDone) ? reinterpret_cast<waiter_base*>(w & ~std::uintptr_t(1)) : nullptr;
					if (word.compare_exchange_weak(w, kDone, std::memory_order_acq_rel, std::memory_order_relaxed)) break;
				}
				while (list) {
					waiter_base* next = list->next;
					list->next = nullptr;
					list->notify(list);
					list = next;
				}
			}

			void attach_or_start(waiter_base* node) noexcept {
				std::uintptr_t w = word.load(std::memory_order_acquire);
				for (;;) {
					if (w == kDone) { node->notify(node); return; }
					if (w == kIdle) {
						node->next = nullptr;
						if (word.compare_exchange_weak(w, reinterpret_cast<std::uintptr_t>(node) | 1u,
							std::memory_order_acq_rel, std::memory_order_relaxed)) {
							exec::start(inner_op);
							return;
						}
						continue;
					}
					node->next = (w > kDone) ? reinterpret_cast<waiter_base*>(w & ~std::uintptr_t(1)) : nullptr;
					if (word.compare_exchange_weak(w, reinterpret_cast<std::uintptr_t>(node) | 1u,
						std::memory_order_acq_rel, std::memory_order_relaxed)) return;
				}
			}
		};

		template <typename S>
		struct split_sender {
			using sender_concept = sender_t;
			using state_t = split_shared_state<S>;
			state_t* state{ nullptr };

			explicit split_sender(S&& s) : state(new state_t(std::move(s))) {}
			split_sender(const split_sender& o) noexcept : state(o.state) { if (state) state->add_ref(); }
			split_sender(split_sender&& o) noexcept : state(std::exchange(o.state, nullptr)) {}
			split_sender& operator=(const split_sender& o) noexcept {
				if (this != &o) { if (state) state->release(); state = o.state; if (state) state->add_ref(); }
				return *this;
			}
			split_sender& operator=(split_sender&& o) noexcept {
				if (this != &o) { if (state) state->release(); state = std::exchange(o.state, nullptr); }
				return *this;
			}
			~split_sender() noexcept { if (state) state->release(); }

			template <typename Env = empty_env>
			static constexpr auto get_completion_signatures() noexcept {
				return typename split_value_sigs<typename state_t::val_t>::type{};
			}

			template <typename R>
			struct op : state_t::waiter_base {
				using operation_state_concept = operation_state_t;
				state_t* state;
				[[no_unique_address]] R rcvr;
				op(state_t* st, R&& r) : state(st), rcvr(std::move(r)) {
					state->add_ref();
					this->notify = [](typename state_t::waiter_base* base) noexcept {
						auto* self = static_cast<op*>(base);
						state_t* s = self->state;
						if (s->st == state_t::status::value) {
							auto copy = *s->value;
							std::apply([self](auto&&... vs) {
								exec::set_value(std::move(self->rcvr), std::forward<decltype(vs)>(vs)...);
							}, std::move(copy));
						} else if (s->st == state_t::status::error) {
							exec::set_error(std::move(self->rcvr), s->error);
						} else { exec::set_stopped(std::move(self->rcvr)); }
					};
				}
				op(const op&) = delete;
				op& operator=(const op&) = delete;
				~op() noexcept { if (state) state->release(); }
				void start() noexcept { state->attach_or_start(this); }
			};

			template <receiver R> auto connect(R&& r) const { return op<std::decay_t<R>>(state, std::forward<R>(r)); }
		};

		struct split_closure : sender_adaptor_closure<split_closure> {
			template <sender S> [[nodiscard]] auto operator()(S&& s) const { return split_sender<std::decay_t<S>>(std::forward<S>(s)); }
		};
	}

	template <sender... Sndrs> [[nodiscard]] constexpr auto when_all(Sndrs&&... s) {
		return detail::when_all_sender<std::decay_t<Sndrs>...>{ std::tuple<std::decay_t<Sndrs>...>(std::forward<Sndrs>(s)...) };
	}
	template <sender... Sndrs> [[nodiscard]] constexpr auto when_all_with_variant(Sndrs&&... s) {
		return when_all(into_variant(std::forward<Sndrs>(s))...);
	}
	template <sender S> [[nodiscard]] auto split(S&& s) { return detail::split_sender<std::decay_t<S>>(std::forward<S>(s)); }
	[[nodiscard]] constexpr auto split() noexcept { return detail::split_closure{}; }

	// =========================================================================
	// 12. sync_wait / sync_wait_with_variant
	// =========================================================================

	namespace detail {
		template <typename ValueTuple>
		struct sync_wait_state {
			run_loop loop;
			std::optional<ValueTuple> value;
			std::exception_ptr error;
			bool stopped{ false };
		};
		template <typename ValueTuple>
		struct sync_wait_receiver {
			using receiver_concept = receiver_t;
			sync_wait_state<ValueTuple>* state;
			struct env_t {
				run_loop* loop;
				[[nodiscard]] auto query(get_delegation_scheduler_t) const noexcept { return loop->get_scheduler(); }
			};
			[[nodiscard]] env_t get_env() const noexcept { return { &state->loop }; }
			template <typename... As> void set_value(As&&... as) noexcept {
				try { state->value.emplace(std::forward<As>(as)...); }
				catch (...) { state->error = std::current_exception(); }
				state->loop.finish();
			}
			template <typename E> void set_error(E&& e) noexcept {
				if constexpr (std::same_as<std::decay_t<E>, std::exception_ptr>) state->error = std::forward<E>(e);
				else state->error = std::make_exception_ptr(std::forward<E>(e));
				state->loop.finish();
			}
			void set_stopped() noexcept { state->stopped = true; state->loop.finish(); }
		};
	}

	template <sender S>
	[[nodiscard]] auto sync_wait(S&& s) {
		using val_t = typename detail::first_value_tuple<completion_signatures_of_t<S, empty_env>>::type;
		detail::sync_wait_state<val_t> state;
		auto op = connect(std::forward<S>(s), detail::sync_wait_receiver<val_t>{ &state });
		start(op);
		state.loop.run();
		if (state.error) std::rethrow_exception(state.error);
		return std::move(state.value);
	}
	template <sender S> [[nodiscard]] auto sync_wait_with_variant(S&& s) {
		return sync_wait(into_variant(std::forward<S>(s)));
	}

	// =========================================================================
	// 13. Coroutine Interop: as_awaitable / with_awaitable_senders
	// =========================================================================

	namespace detail {
		template <typename S>
		struct sender_awaitable {
			using val_t = typename first_value_tuple<completion_signatures_of_t<S, empty_env>>::type;
			using result_t = std::conditional_t<std::tuple_size_v<val_t> == 0, void,
				std::conditional_t<std::tuple_size_v<val_t> == 1,
					std::tuple_element_t<0, std::conditional_t<std::tuple_size_v<val_t> == 0, std::tuple<std::monostate>, val_t>>,
					val_t>>;

			void complete() noexcept {
				if (state.exchange(2, std::memory_order_acq_rel) == 1) {
					cont.resume();
				}
			}

			struct rcvr {
				using receiver_concept = receiver_t;
				sender_awaitable* self;
				[[nodiscard]] empty_env get_env() const noexcept { return {}; }
				template <typename... As> void set_value(As&&... as) noexcept {
					try { self->value.emplace(std::forward<As>(as)...); }
					catch (...) { self->error = std::current_exception(); }
					self->complete();
				}
				template <typename E> void set_error(E&& e) noexcept {
					if constexpr (std::same_as<std::decay_t<E>, std::exception_ptr>) self->error = std::forward<E>(e);
					else self->error = std::make_exception_ptr(std::forward<E>(e));
					self->complete();
				}
				void set_stopped() noexcept {
					self->stopped = true;
					self->complete();
				}
			};

			std::coroutine_handle<> cont{};
			std::optional<val_t> value{};
			std::exception_ptr error{};
			bool stopped{ false };
			std::atomic<std::uint8_t> state{ 0 };
			connect_result_t<S, rcvr> op;

			explicit sender_awaitable(S&& s) : op(connect(std::move(s), rcvr{ this })) {}
			sender_awaitable(const sender_awaitable&) = delete;
			sender_awaitable& operator=(const sender_awaitable&) = delete;
			[[nodiscard]] bool await_ready() const noexcept { return false; }
			bool await_suspend(std::coroutine_handle<> h) noexcept {
				cont = h;
				start(op);
				return state.exchange(1, std::memory_order_acq_rel) != 2;
			}
			result_t await_resume() {
				if (error) std::rethrow_exception(error);
				if (stopped) throw std::runtime_error("sender stopped");
				if constexpr (std::tuple_size_v<val_t> == 0) return;
				else if constexpr (std::tuple_size_v<val_t> == 1) return std::get<0>(std::move(*value));
				else return std::move(*value);
			}
		};
	}

	template <sender S> [[nodiscard]] auto as_awaitable(S&& s) {
		return detail::sender_awaitable<std::decay_t<S>>(std::forward<S>(s));
	}
	template <typename Promise>
	struct with_awaitable_senders {
		template <typename Value>
		[[nodiscard]] decltype(auto) await_transform(Value&& val) {
			if constexpr (sender<Value>) return as_awaitable(std::forward<Value>(val));
			else return std::forward<Value>(val);
		}
	};

} // namespace exec

// =============================================================================
// common::lazy_task & combinators (unified, hardened, bridged to exec::*)
// =============================================================================

namespace common {
	export template <typename T>
	class lazy_task;

	// @brief executor 抽象特征。
	export template <typename E>
	struct executor_traits {
		static std::size_t worker_count(E& e) noexcept { return e.worker_count(); }
		static bool submit(E& e, std::move_only_function<void()> work) noexcept { return e.submit_work(std::move(work)); }
		static bool is_worker_of(const E& e) noexcept { return e.is_worker_of(); }
		static bool try_run_one(E& e) noexcept { return e.try_run_one(); }
		static bool stop_requested(const E& e) noexcept { return e.stop_requested(); }
	};

	template <>
	struct executor_traits<async::thread_pool> {
		static std::size_t worker_count(async::thread_pool& pool) noexcept { return pool.snapshot().thread_count; }
		static bool submit(async::thread_pool& pool, std::move_only_function<void()> work) noexcept {
			try {
				if (pool.stop_requested()) return false;
				pool.enqueue_detach(std::move(work));
				return true;
			} catch (...) { return false; }
		}
		static bool is_worker_of(const async::thread_pool& pool) noexcept { return async::thread_pool::current() == &pool; }
		static bool try_run_one(async::thread_pool& pool) noexcept { return pool.try_run_one(); }
		static bool stop_requested(const async::thread_pool& pool) noexcept { return pool.stop_requested(); }
	};

	export template <typename E>
	concept executor = requires(E& e, std::move_only_function<void()> work) {
		{ executor_traits<std::remove_cvref_t<E>>::submit(e, std::move(work)) } -> std::same_as<bool>;
		{ executor_traits<std::remove_cvref_t<E>>::worker_count(e) } -> std::convertible_to<std::size_t>;
		{ executor_traits<std::remove_cvref_t<E>>::is_worker_of(std::as_const(e)) } -> std::same_as<bool>;
		{ executor_traits<std::remove_cvref_t<E>>::try_run_one(e) } -> std::same_as<bool>;
		{ executor_traits<std::remove_cvref_t<E>>::stop_requested(std::as_const(e)) } -> std::same_as<bool>;
	};

	namespace detail {
		template <typename> inline constexpr bool dependent_false_v = false;
		template <typename T> using value_storage_t = std::conditional_t<std::is_void_v<T>, std::monostate, T>;

		template <typename Fn>
		struct scope_exit {
			Fn fn;
			explicit scope_exit(Fn&& action) noexcept : fn(std::forward<Fn>(action)) {}
			scope_exit(const scope_exit&) = delete;
			scope_exit& operator=(const scope_exit&) = delete;
			~scope_exit() { fn(); }
		};
		template <typename Fn> scope_exit(Fn) -> scope_exit<Fn>;

		inline std::size_t compute_chunk_size(std::size_t n, std::size_t workers) noexcept {
			if (n == 0 || workers == 0) return 1;
			const std::size_t target = workers * 4;
			return n <= target ? 1 : n / target;
		}

		template <typename Fn, typename Element>
		decltype(auto) invoke_element(Fn& fn, Element& element, std::stop_token token) {
			if constexpr (std::invocable<Fn&, Element&, std::stop_token>) return std::invoke(fn, element, token);
			else if constexpr (std::invocable<Fn&, Element&>) return std::invoke(fn, element);
			else static_assert(dependent_false_v<Fn>, "callback must be invocable as fn(element) or fn(element, std::stop_token)");
		}

		struct completion_counter {
			explicit completion_counter(std::size_t count) noexcept : remaining(count) {}
			std::atomic<std::size_t> remaining;
			void count_down() noexcept {
				if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) remaining.notify_all();
			}
			[[nodiscard]] bool try_wait() const noexcept { return remaining.load(std::memory_order_acquire) == 0; }
			void wait() const noexcept {
				std::size_t c = remaining.load(std::memory_order_acquire);
				while (c != 0) {
					remaining.wait(c, std::memory_order_acquire);
					c = remaining.load(std::memory_order_acquire);
				}
			}
		};

		struct error_slot {
			std::atomic<bool> claimed{ false };
			std::atomic<bool> published{ false };
			std::exception_ptr error;
			void capture(std::exception_ptr value) noexcept {
				bool expected = false;
				if (claimed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
					error = std::move(value);
					published.store(true, std::memory_order_release);
				}
			}
			[[nodiscard]] std::exception_ptr get() const noexcept {
				return published.load(std::memory_order_acquire) ? error : std::exception_ptr{};
			}
		};

		// 栈上 dispatch_context：消除每次 parallel_dispatch 的 N+1 次 shared_ptr 分配。
		template <typename Work>
		struct dispatch_context {
			std::size_t n;
			std::size_t chunk;
			std::size_t num_chunks;
			completion_counter done;
			std::atomic<std::size_t> cursor{ 0 };
			std::atomic<std::size_t> active_tasks{ 0 };
			error_slot first_error;
			std::stop_source* stop_src;
			Work work;

			dispatch_context(std::size_t n_, std::size_t c_, std::size_t nc_, std::stop_source* s, Work w)
				: n(n_), chunk(c_), num_chunks(nc_), done(nc_), stop_src(s), work(std::move(w)) {}

			void run_chunk(std::size_t chunk_index) noexcept {
				scope_exit dec{ [this]() noexcept { done.count_down(); } };
				try {
					const std::size_t start = chunk_index * chunk;
					work(start, std::min(n, start + chunk), stop_src->get_token());
				} catch (...) {
					first_error.capture(std::current_exception());
					stop_src->request_stop();
				}
			}

			void worker_body() noexcept {
				for (;;) {
					const std::size_t idx = cursor.fetch_add(1, std::memory_order_relaxed);
					if (idx >= num_chunks) break;
					if (stop_src->stop_requested()) { done.count_down(); continue; }
					run_chunk(idx);
				}
			}

			void finish_worker() noexcept {
				if (active_tasks.fetch_sub(1, std::memory_order_acq_rel) == 1) active_tasks.notify_all();
			}
		};

		template <typename Work>
		struct worker_active_guard {
			dispatch_context<Work>* ctx{ nullptr };
			explicit worker_active_guard(dispatch_context<Work>* c) noexcept : ctx(c) {}
			worker_active_guard(const worker_active_guard&) = delete;
			worker_active_guard& operator=(const worker_active_guard&) = delete;
			worker_active_guard(worker_active_guard&& o) noexcept : ctx(std::exchange(o.ctx, nullptr)) {}
			worker_active_guard& operator=(worker_active_guard&& o) noexcept {
				if (this != &o) { finish(); ctx = std::exchange(o.ctx, nullptr); }
				return *this;
			}
			void finish() noexcept { if (auto* c = std::exchange(ctx, nullptr)) c->finish_worker(); }
			~worker_active_guard() { finish(); }
		};

		template <typename E, typename Work>
		void parallel_dispatch_with_source(E& exec, std::size_t n, Work&& work,
			const std::shared_ptr<std::stop_source>& requested_source) {
			if (n == 0) return;
			using traits = executor_traits<std::remove_cvref_t<E>>;
			using work_type = std::decay_t<Work>;
			std::stop_source local_src;
			std::stop_source* source = requested_source ? requested_source.get() : &local_src;
			const std::size_t workers = traits::worker_count(exec);
			if (workers == 0) {
				work(std::size_t{ 0 }, n, source->get_token());
				return;
			}
			const std::size_t chunk = compute_chunk_size(n, workers);
			const std::size_t num_chunks = (n + chunk - 1) / chunk;
			dispatch_context<work_type> ctx(n, chunk, num_chunks, source, work_type(std::forward<Work>(work)));

			std::size_t submitted = 0;
			const std::size_t submit_count = std::min(workers, num_chunks);
			for (std::size_t i = 0; i < submit_count; ++i) {
				ctx.active_tasks.fetch_add(1, std::memory_order_acq_rel);
				worker_active_guard<work_type> guard(&ctx);
				std::move_only_function<void()> job = [g = std::move(guard)]() mutable noexcept {
					g.ctx->worker_body();
					g.finish();
				};
				if (traits::submit(exec, std::move(job))) {
					++submitted;
				} else {
					ctx.first_error.capture(std::make_exception_ptr(
						std::runtime_error("executor rejected parallel dispatch work")));
					source->request_stop();
					break;
				}
			}
			if (submitted == 0) ctx.worker_body();

			const bool is_worker = traits::is_worker_of(exec);
			while (!ctx.done.try_wait()) {
				if (!is_worker || !traits::try_run_one(exec)) ctx.done.wait();
			}
			for (;;) {
				const std::size_t active = ctx.active_tasks.load(std::memory_order_acquire);
				if (active == 0) break;
				if (!is_worker || !traits::try_run_one(exec)) ctx.active_tasks.wait(active, std::memory_order_acquire);
			}
			if (const std::exception_ptr error = ctx.first_error.get()) std::rethrow_exception(error);
		}

		template <typename E, typename Range, typename Fn>
		void dispatch_range(E& exec, Range& range, Fn&& fn, const std::shared_ptr<std::stop_source>& stop_src) {
			using Iter = std::ranges::iterator_t<Range>;
			if constexpr (std::random_access_iterator<Iter>) {
				auto first = std::ranges::begin(range);
				const auto dist = std::ranges::end(range) - first;
				if (dist <= 0) return;
				parallel_dispatch_with_source(exec, static_cast<std::size_t>(dist),
					[first, &fn](std::size_t s, std::size_t e, std::stop_token tok) {
						for (std::size_t i = s; i < e; ++i) {
							if (tok.stop_requested()) return;
							auto&& el = *(first + static_cast<std::iter_difference_t<Iter>>(i));
							invoke_element(fn, el, tok);
						}
					}, stop_src);
			} else if constexpr (std::forward_iterator<Iter>) {
				std::vector<Iter> iters;
				for (auto it = std::ranges::begin(range), last = std::ranges::end(range); it != last; ++it) iters.push_back(it);
				if (iters.empty()) return;
				parallel_dispatch_with_source(exec, iters.size(),
					[&iters, &fn](std::size_t s, std::size_t e, std::stop_token tok) {
						for (std::size_t i = s; i < e; ++i) {
							if (tok.stop_requested()) return;
							auto&& el = *iters[i];
							invoke_element(fn, el, tok);
						}
					}, stop_src);
			} else {
				using Value = std::iter_value_t<Iter>;
				static_assert(std::copy_constructible<Value>, "dispatch_range: input-only element must be copy constructible");
				std::vector<Value> elems;
				for (auto it = std::ranges::begin(range), last = std::ranges::end(range); it != last; ++it) elems.push_back(*it);
				if (elems.empty()) return;
				parallel_dispatch_with_source(exec, elems.size(),
					[&elems, &fn](std::size_t s, std::size_t e, std::stop_token tok) {
						for (std::size_t i = s; i < e; ++i) {
							if (tok.stop_requested()) return;
							invoke_element(fn, elems[i], tok);
						}
					}, stop_src);
			}
		}

		// @brief 扁平 stop 控制：转发深度恒为 1。
		struct stop_control {
			using stop_link = std::unique_ptr<std::stop_callback<std::move_only_function<void()>>>;
			std::shared_ptr<std::stop_source> token_source;
			std::vector<std::shared_ptr<std::stop_source>> leaves;
			std::vector<stop_link> links;

			explicit stop_control(std::shared_ptr<std::stop_source> source) : token_source(std::move(source)) {
				if (token_source) leaves.push_back(token_source);
			}
			stop_control() : token_source(std::make_shared<std::stop_source>()) {}
			[[nodiscard]] std::stop_token token() const noexcept { return token_source->get_token(); }

			void add_leaf(const std::shared_ptr<std::stop_source>& leaf, bool reflect) {
				if (!leaf) return;
				for (const auto& existing : leaves) if (existing == leaf) return;
				leaves.push_back(leaf);
				if (!reflect || leaf == token_source) return;
				const std::stop_token tok = leaf->get_token();
				if (tok.stop_possible()) {
					std::weak_ptr<std::stop_source> weak = token_source;
					try {
						links.push_back(std::make_unique<std::stop_callback<std::move_only_function<void()>>>(
							tok, std::move_only_function<void()>([weak] { if (auto l = weak.lock()) l->request_stop(); })));
					} catch (...) {}
				}
			}

			bool request() noexcept {
				bool triggered = token_source->request_stop();
				for (const auto& leaf : leaves) if (leaf && leaf != token_source) triggered = leaf->request_stop() || triggered;
				return triggered;
			}
		};

		struct stop_combiner;
		template <typename T> struct lazy_state;
		template <typename T> struct coro_task;
		struct lazy_task_factory;

		template <typename T> lazy_task<T> adopt_coro_task(coro_task<T> coro, std::shared_ptr<stop_control> stop);
		template <typename T> std::shared_ptr<stop_control> task_stop_control(const lazy_task<T>& task);
		template <typename T> std::shared_ptr<lazy_state<T>> task_state(const lazy_task<T>& task);
		template <typename T> std::shared_ptr<stop_control> make_downstream_stop_control(const lazy_task<T>& upstream);
		template <typename U> lazy_task<U> wrap_state(std::shared_ptr<lazy_state<U>> state);

		struct deferred_resume_action { deferred_resume_action* next{ nullptr }; std::coroutine_handle<> handle{}; };
		struct deferred_destroy_action { deferred_destroy_action* next{ nullptr }; std::coroutine_handle<> handle{}; };
		struct deferred_release_action { deferred_release_action* next{ nullptr }; std::shared_ptr<void>* owner{ nullptr }; };
		struct coro_deferred_links {
			deferred_resume_action resume;
			deferred_destroy_action destroy;
			deferred_release_action release;
		};

		template <typename Promise>
		inline deferred_resume_action* promise_resume_action(std::coroutine_handle<Promise> handle) noexcept {
			if constexpr (requires(Promise& p) { p.deferred_links.resume; }) return &handle.promise().deferred_links.resume;
			else return nullptr;
		}

		struct sync_context;
		struct sync_post_node {
			sync_post_node* next{ nullptr };
			std::coroutine_handle<> handle{};
			std::coroutine_handle<> destroy_after{};
			sync_context* deferred_context{ nullptr };
		};

		struct sync_context {
			std::atomic<sync_post_node*> pending{ nullptr };
			std::atomic<std::uint64_t> progress{ 0 };
			async::thread_pool* owner_pool{ nullptr };
			std::atomic<std::size_t> refs{ 1 };

			void add_ref() noexcept { refs.fetch_add(1, std::memory_order_acq_rel); }
			void release() noexcept { if (refs.fetch_sub(1, std::memory_order_acq_rel) == 2) refs.notify_all(); }
			[[nodiscard]] bool quiescent() const noexcept {
				return refs.load(std::memory_order_acquire) <= 1 && pending.load(std::memory_order_acquire) == nullptr;
			}
			void post(sync_post_node* node, std::coroutine_handle<> handle) noexcept {
				if (!node) { if (handle) handle.resume(); return; }
				node->handle = handle;
				sync_post_node* old = pending.load(std::memory_order_relaxed);
				do { node->next = old; } while (!pending.compare_exchange_weak(old, node, std::memory_order_release, std::memory_order_relaxed));
				bump();
			}
			void notify_progress() noexcept { bump(); }
			void bump() noexcept {
				progress.fetch_add(1, std::memory_order_acq_rel);
				progress.notify_all();
				if (owner_pool) owner_pool->notify_activity();
			}
			void drain() noexcept {
				sync_post_node* list = pending.exchange(nullptr, std::memory_order_acquire);
				if (!list) return;
				sync_post_node* rev = nullptr;
				while (list) { sync_post_node* next = list->next; list->next = rev; rev = list; list = next; }
				while (rev) {
					sync_post_node* next = rev->next;
					const auto h = std::exchange(rev->handle, {});
					const auto d = std::exchange(rev->destroy_after, {});
					rev->next = nullptr;
					if (d) d.destroy();
					if (h) h.resume();
					rev = next;
				}
			}
		};

		inline thread_local sync_context* active_sync_context = nullptr;

		struct sync_context_ref_guard {
			sync_context* context{ nullptr };
			explicit sync_context_ref_guard(sync_context* ctx) noexcept : context(ctx) {}
			sync_context_ref_guard(const sync_context_ref_guard&) = delete;
			sync_context_ref_guard& operator=(const sync_context_ref_guard&) = delete;
			~sync_context_ref_guard() { if (context) context->release(); }
		};

		struct async_waiter_node {
			std::coroutine_handle<> handle{};
			sync_context* context{ nullptr };
			async_waiter_node* next{ nullptr };
			std::atomic<unsigned char> phase{ 0 };
			sync_post_node post_node;
			deferred_resume_action resume_action;
		};

		struct trampoline_coro {
			struct promise_type {
				trampoline_coro get_return_object() noexcept { return trampoline_coro{ std::coroutine_handle<promise_type>::from_promise(*this) }; }
				std::suspend_always initial_suspend() const noexcept { return {}; }
				std::suspend_always final_suspend() const noexcept { return {}; }
				void return_void() const noexcept {}
				void unhandled_exception() noexcept { std::terminate(); }
			};
			std::coroutine_handle<promise_type> handle{};
			explicit trampoline_coro(std::coroutine_handle<promise_type> h) noexcept : handle(h) {}
		};

		inline thread_local bool t_deferred_destroyed = false;

		struct deferred_runtime {
			bool trampoline_active{ false };
			bool destroying{ false };
			bool draining{ false };
			std::coroutine_handle<> trampoline{};
			deferred_resume_action* resume_head{ nullptr };
			deferred_resume_action* resume_tail{ nullptr };
			sync_post_node* post_head{ nullptr };
			sync_post_node* post_tail{ nullptr };
			deferred_destroy_action* destroy_head{ nullptr };
			deferred_destroy_action* destroy_tail{ nullptr };
			deferred_release_action* release_head{ nullptr };
			deferred_release_action* release_tail{ nullptr };

			~deferred_runtime() {
				t_deferred_destroyed = true;
				if (trampoline) trampoline.destroy();
				while (post_head) {
					auto* n = post_head; post_head = n->next; n->next = nullptr;
					if (n->deferred_context) { n->deferred_context->release(); n->deferred_context = nullptr; }
				}
				while (release_head) {
					auto* a = release_head; release_head = a->next; a->next = nullptr;
					if (a->owner) { a->owner->reset(); a->owner = nullptr; }
				}
				post_tail = nullptr; release_tail = nullptr;
				resume_head = resume_tail = nullptr;
				destroy_head = destroy_tail = nullptr;
			}
		};

		inline deferred_runtime& tls_deferred() noexcept {
			static thread_local deferred_runtime runtime;
			return runtime;
		}

		template <typename Node>
		inline void push_intrusive(Node*& head, Node*& tail, Node& item) noexcept {
			item.next = nullptr;
			if (tail) tail->next = &item; else head = &item;
			tail = &item;
		}

		inline void schedule_resume(deferred_resume_action& a, std::coroutine_handle<> h) noexcept {
			if (h) { a.handle = h; auto& r = tls_deferred(); push_intrusive(r.resume_head, r.resume_tail, a); }
		}
		inline void schedule_post(sync_context& ctx, sync_post_node* n, std::coroutine_handle<> h,
			std::coroutine_handle<> destroy_after = {}) noexcept {
			ctx.add_ref(); n->handle = h; n->destroy_after = destroy_after; n->deferred_context = &ctx;
			auto& r = tls_deferred(); push_intrusive(r.post_head, r.post_tail, *n);
		}
		inline void schedule_notify(sync_context& ctx, sync_post_node* n) noexcept {
			schedule_post(ctx, n, {}, {});
		}
		inline void schedule_destroy(deferred_destroy_action& a, std::coroutine_handle<> h) noexcept {
			if (h) { a.handle = h; auto& r = tls_deferred(); push_intrusive(r.destroy_head, r.destroy_tail, a); }
		}
		inline void schedule_release(deferred_release_action& a, std::shared_ptr<void>& owner) noexcept {
			if (owner) { a.owner = &owner; auto& r = tls_deferred(); push_intrusive(r.release_head, r.release_tail, a); }
		}

		inline void drain_destroy_queue() noexcept {
			auto& r = tls_deferred();
			if (r.destroying) return;
			r.destroying = true;
			while (r.destroy_head) {
				auto* a = r.destroy_head;
				r.destroy_head = a->next;
				if (!r.destroy_head) r.destroy_tail = nullptr;
				a->next = nullptr;
				if (auto h = std::exchange(a->handle, {})) h.destroy();
			}
			r.destroying = false;
		}

		template <typename Promise>
		inline void destroy_coroutine_iteratively(std::coroutine_handle<Promise> h) noexcept {
			if (!h) return;
			if (t_deferred_destroyed) { h.destroy(); return; }
			if constexpr (requires(Promise& p) { p.deferred_links.destroy; }) {
				auto& a = h.promise().deferred_links.destroy;
				a.handle = std::coroutine_handle<>::from_address(h.address());
				auto& r = tls_deferred();
				push_intrusive(r.destroy_head, r.destroy_tail, a);
				if (!r.draining) drain_destroy_queue();
			} else { h.destroy(); }
		}

		inline void drain_deferred_runtime() noexcept {
			auto& r = tls_deferred();
			const bool was = r.draining;
			r.draining = true;
			for (;;) {
				if (r.resume_head) {
					auto* list = std::exchange(r.resume_head, nullptr); r.resume_tail = nullptr;
					while (list) {
						auto* a = list; list = a->next; a->next = nullptr;
						if (auto h = std::exchange(a->handle, {})) h.resume();
					}
					continue;
				}
				if (r.release_head) {
					auto* list = std::exchange(r.release_head, nullptr); r.release_tail = nullptr;
					while (list) {
						auto* a = list; list = a->next; a->next = nullptr;
						if (auto* o = std::exchange(a->owner, nullptr)) o->reset();
					}
					continue;
				}
				if (r.post_head) {
					auto* list = std::exchange(r.post_head, nullptr); r.post_tail = nullptr;
					while (list) {
						auto* n = list; list = n->next; n->next = nullptr;
						sync_context* ctx = std::exchange(n->deferred_context, nullptr);
						const auto h = n->handle;
						if (ctx) {
							if (h) ctx->post(n, h);
							else { n->destroy_after = {}; ctx->notify_progress(); }
							ctx->release();
						} else if (h) { h.resume(); }
					}
					continue;
				}
				if (r.destroy_head) { drain_destroy_queue(); continue; }
				break;
			}
			r.draining = was;
		}

		inline trampoline_coro trampoline_main() {
			auto& r = tls_deferred();
			for (;;) {
				r.trampoline_active = true;
				drain_deferred_runtime();
				r.trampoline_active = false;
				co_await std::suspend_always{};
			}
		}

		inline std::coroutine_handle<> ensure_trampoline() noexcept {
			auto& r = tls_deferred();
			if (!r.trampoline) r.trampoline = trampoline_main().handle;
			return r.trampoline;
		}

		inline void flush_deferred_actions() noexcept {
			auto& r = tls_deferred();
			if (r.trampoline_active) return;
			if (!r.resume_head && !r.post_head && !r.destroy_head && !r.release_head) return;
			ensure_trampoline().resume();
		}

		inline void resume_waiter_nodes(async_waiter_node* list) noexcept {
			while (list) {
				auto* next = list->next;
				const auto h = list->handle;
				sync_context* ctx = list->context;
				if (list->phase.exchange(2, std::memory_order_acq_rel) == 1) {
					if (ctx) schedule_post(*ctx, &list->post_node, h);
					else schedule_resume(list->resume_action, h);
				}
				list = next;
			}
		}

		struct final_awaiter {
			[[nodiscard]] bool await_ready() const noexcept { return false; }

			template <typename Promise>
			std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept {
				Promise& p = handle.promise();
				std::coroutine_handle<> cont = std::exchange(p.continuation, {});
				deferred_resume_action* cont_res = std::exchange(p.continuation_resume, nullptr);
				sync_context* ctx = std::exchange(p.sync_ctx, nullptr);
				sync_context_ref_guard ctx_guard{ ctx };
				std::shared_ptr<void> self_owner = std::exchange(p.self_owner, {});
				auto* state = p.state;

				p.finalize();

				if (!state) {
					if (!cont) return std::noop_coroutine();
					if (ctx && ctx != active_sync_context) {
						schedule_post(*ctx, &p.post_node, cont);
						return tls_deferred().trampoline_active ? std::noop_coroutine() : ensure_trampoline();
					}
					return cont;
				}

				state->handle = {};
				const auto frame = std::coroutine_handle<>::from_address(handle.address());
				bool handed_off = false;
				if (ctx && ctx != active_sync_context && cont) {
					schedule_post(*ctx, &p.post_node, cont, frame);
					cont = {};
					handed_off = true;
				}
				if (!handed_off) {
					schedule_destroy(p.deferred_links.destroy, frame);
					if (ctx && ctx != active_sync_context && !cont) schedule_notify(*ctx, &p.post_node);
				}

				if (async_waiter_node* waiters = state->finish_and_take_waiters()) {
					resume_waiter_nodes(waiters);
				}
				std::coroutine_handle<> direct{};
				if (cont) {
					if (cont_res) schedule_resume(*cont_res, cont);
					else direct = cont;
				}
				if (self_owner) {
					p.self_owner = std::move(self_owner);
					schedule_release(p.deferred_links.release, p.self_owner);
				}
				if (direct) return direct;
				return tls_deferred().trampoline_active ? std::noop_coroutine() : ensure_trampoline();
			}
			void await_resume() const noexcept {}
		};

		template <typename T>
		struct promise_return_base {
			std::optional<T> value;
			void return_value(T result) { value.emplace(std::move(result)); }
		};
		template <>
		struct promise_return_base<void> {
			void return_void() const noexcept {}
		};

		// @brief 统一的惰性求值协程模板（合并 T 与 void）。
		template <typename T>
		struct coro_task {
			struct promise_type : promise_return_base<T> {
				lazy_state<T>* state{ nullptr };
				std::coroutine_handle<> continuation{};
				deferred_resume_action* continuation_resume{ nullptr };
				std::shared_ptr<void> self_owner;
				sync_context* sync_ctx{ nullptr };
				sync_post_node post_node;
				coro_deferred_links deferred_links;
				std::exception_ptr exception;

				~promise_type() noexcept { if (sync_ctx) sync_ctx->release(); }
				coro_task get_return_object() { return coro_task{ std::coroutine_handle<promise_type>::from_promise(*this) }; }
				std::suspend_always initial_suspend() const noexcept { return {}; }
				final_awaiter final_suspend() const noexcept { return {}; }
				void unhandled_exception() noexcept { exception = std::current_exception(); }
				void finalize() noexcept;
			};

			using handle_type = std::coroutine_handle<promise_type>;
			handle_type handle{};

			coro_task() = default;
			explicit coro_task(handle_type h) noexcept : handle(h) {}
			coro_task(const coro_task&) = delete;
			coro_task& operator=(const coro_task&) = delete;
			coro_task(coro_task&& o) noexcept : handle(std::exchange(o.handle, {})) {}
			coro_task& operator=(coro_task&& o) noexcept {
				if (this != &o) { if (handle) handle.destroy(); handle = std::exchange(o.handle, {}); }
				return *this;
			}
			~coro_task() { if (handle) handle.destroy(); }
			handle_type release() noexcept { return std::exchange(handle, {}); }
		};

		// @brief 统一的任务共享状态（合并 T 与 void）：单原子状态字 + 即时销毁根帧。
		template <typename T>
		struct lazy_state {
			static constexpr std::uintptr_t kIdle = 0;
			static constexpr std::uintptr_t kRunning = 1;
			static constexpr std::uintptr_t kDone = 2;

			std::atomic<std::uintptr_t> word{ kIdle };
			typename coro_task<T>::handle_type handle{};
			std::optional<value_storage_t<T>> value;
			std::exception_ptr error;
			std::shared_ptr<stop_control> stop;

			~lazy_state() {
				if (auto h = std::exchange(handle, {})) destroy_coroutine_iteratively(h);
			}
			[[nodiscard]] bool is_done() const noexcept { return word.load(std::memory_order_acquire) == kDone; }
			void wait_done() const noexcept {
				std::uintptr_t w = word.load(std::memory_order_acquire);
				while (w != kDone) {
					word.wait(w, std::memory_order_acquire);
					w = word.load(std::memory_order_acquire);
				}
			}
			void store_result(std::exception_ptr failure, [[maybe_unused]] std::optional<value_storage_t<T>>&& result = {}) noexcept {
				if (failure) { error = std::move(failure); return; }
				if constexpr (!std::is_void_v<T>) {
					try { value.emplace(std::move(*result)); }
					catch (...) { error = std::current_exception(); }
				}
			}
			async_waiter_node* finish_and_take_waiters() noexcept {
				std::uintptr_t w = word.load(std::memory_order_acquire);
				for (;;) {
					auto* head = (w > kDone) ? reinterpret_cast<async_waiter_node*>(w & ~std::uintptr_t(1)) : nullptr;
					if (word.compare_exchange_weak(w, kDone, std::memory_order_acq_rel, std::memory_order_acquire)) {
						word.notify_all();
						return head;
					}
				}
			}
			bool push_waiter(async_waiter_node* node) noexcept {
				std::uintptr_t w = word.load(std::memory_order_acquire);
				for (;;) {
					if (w == kDone) return false;
					node->next = (w > kDone) ? reinterpret_cast<async_waiter_node*>(w & ~std::uintptr_t(1)) : nullptr;
					if (word.compare_exchange_weak(w, reinterpret_cast<std::uintptr_t>(node) | 1u,
						std::memory_order_acq_rel, std::memory_order_acquire)) return true;
				}
			}
		};

		template <typename T>
		void coro_task<T>::promise_type::finalize() noexcept {
			if (!state) return;
			if constexpr (std::is_void_v<T>) state->store_result(exception);
			else state->store_result(exception, std::move(this->value));
		}

		inline void signal_gate_state(lazy_state<void>& state) noexcept {
			if (auto* waiters = state.finish_and_take_waiters()) resume_waiter_nodes(waiters);
			flush_deferred_actions();
		}

		template <typename State>
		void wait_state_done(State& state, bool use_context = false) noexcept {
			for (;;) {
				sync_context* ctx = use_context ? active_sync_context : nullptr;
				if (ctx) ctx->drain();
				if (state.is_done()) return;
				async::thread_pool* pool = async::thread_pool::current();
				if (pool && pool->try_run_one()) continue;
				if (ctx) {
					const std::uint64_t prog = ctx->progress.load(std::memory_order_acquire);
					if (ctx->pending.load(std::memory_order_acquire) != nullptr
						|| ctx->progress.load(std::memory_order_acquire) != prog
						|| state.is_done()) continue;
					if (pool) {
						const std::uint64_t epoch = pool->activity_epoch();
						if (ctx->pending.load(std::memory_order_acquire) != nullptr
							|| ctx->progress.load(std::memory_order_acquire) != prog
							|| state.is_done()) continue;
						if (pool->try_run_one()) continue;
						pool->wait_activity(epoch);
						continue;
					}
					ctx->progress.wait(prog, std::memory_order_acquire);
					continue;
				}
				state.wait_done();
				return;
			}
		}

		inline void wait_context_quiescent(sync_context& ctx) noexcept {
			for (;;) {
				ctx.drain();
				if (ctx.quiescent()) return;
				if (ctx.pending.load(std::memory_order_acquire) != nullptr) continue;
				const std::size_t obs = ctx.refs.load(std::memory_order_acquire);
				if (obs <= 1) continue;
				ctx.refs.wait(obs, std::memory_order_acquire);
			}
		}

		// @brief 统一的 coro_task awaiter。
		template <typename T>
		struct coro_task_awaiter {
			typename coro_task<T>::handle_type handle{};
			[[nodiscard]] bool await_ready() const noexcept { return !handle || handle.done(); }
			template <typename Promise>
			std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> parent) noexcept {
				if constexpr (requires(Promise& p) { p.sync_ctx; }) {
					sync_context* ctx = parent.promise().sync_ctx;
					if (ctx) ctx->add_ref();
					handle.promise().sync_ctx = ctx;
				}
				handle.promise().continuation = parent;
				handle.promise().continuation_resume = promise_resume_action(parent);
				return handle;
			}
			T await_resume() {
				auto& p = handle.promise();
				if (p.exception) std::rethrow_exception(p.exception);
				if constexpr (!std::is_void_v<T>) return std::move(*p.value);
			}
		};
		template <typename T>
		coro_task_awaiter<T> operator co_await(coro_task<T>&& task) noexcept { return { task.handle }; }

		// @brief 统一的 lazy_task awaiter（合并 T 与 void）。
		template <typename T>
		struct lazy_awaiter {
			std::shared_ptr<lazy_state<T>> state;
			bool inline_start{ false };
			async_waiter_node node;

			explicit lazy_awaiter(std::shared_ptr<lazy_state<T>> s) noexcept : state(std::move(s)) {}
			lazy_awaiter(const lazy_awaiter&) = delete;
			lazy_awaiter& operator=(const lazy_awaiter&) = delete;
			lazy_awaiter(lazy_awaiter&& o) noexcept : state(std::move(o.state)), inline_start(o.inline_start) {}

			bool await_ready() {
				std::uintptr_t w = state->word.load(std::memory_order_acquire);
				for (;;) {
					if (w == lazy_state<T>::kDone) return true;
					if (w == lazy_state<T>::kIdle) {
						if (state->word.compare_exchange_weak(w, lazy_state<T>::kRunning,
							std::memory_order_acq_rel, std::memory_order_acquire)) {
							inline_start = true;
							return false;
						}
						continue;
					}
					inline_start = false;
					return false;
				}
			}

			template <typename Promise>
			std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> parent) noexcept {
				sync_context* ctx = nullptr;
				if constexpr (requires(Promise& p) { p.sync_ctx; }) ctx = parent.promise().sync_ctx;
				if (inline_start) {
					if (ctx) ctx->add_ref();
					state->handle.promise().sync_ctx = ctx;
					state->handle.promise().continuation = parent;
					auto* pr = promise_resume_action(parent);
					if (!pr) { node.handle = parent; pr = &node.resume_action; }
					state->handle.promise().continuation_resume = pr;
					return state->handle;
				}
				node.handle = parent;
				node.context = ctx;
				node.phase.store(0, std::memory_order_release);
				if (!state->push_waiter(&node)) return parent;
				unsigned char exp = 0;
				if (node.phase.compare_exchange_strong(exp, 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
					return std::noop_coroutine();
				}
				return parent;
			}

			T await_resume() {
				if (state->error) std::rethrow_exception(state->error);
				if constexpr (!std::is_void_v<T>) return *state->value;
			}
		};

		template <typename T, typename Fn>
		coro_task<T> make_leaf_coro(Fn fn) {
			if constexpr (std::is_void_v<T>) { std::invoke(fn); co_return; }
			else { co_return std::invoke(fn); }
		}

		template <typename T, typename Fn>
		std::shared_ptr<lazy_state<T>> make_task_state(Fn&& fn, std::shared_ptr<stop_control> stop) {
			auto state = std::make_shared<lazy_state<T>>();
			state->stop = std::move(stop);
			auto handle = make_leaf_coro<T>(std::forward<Fn>(fn)).release();
			handle.promise().state = state.get();
			state->handle = handle;
			return state;
		}

		struct lazy_task_factory {
			template <typename T, typename Fn>
			static lazy_task<T> make(Fn&& fn, std::shared_ptr<stop_control> stop);
		};

		template <typename T, typename U, typename Fn>
		lazy_task<U> make_then_task(lazy_task<T> upstream, Fn fn);

		template <typename State>
		void drive_lazy_state(State& state) {
			for (;;) {
				if (state.is_done()) {
					if (state.error) std::rethrow_exception(state.error);
					return;
				}
				std::uintptr_t w = state.word.load(std::memory_order_acquire);
				if (w == State::kIdle) {
					if (state.word.compare_exchange_weak(w, State::kRunning,
						std::memory_order_acq_rel, std::memory_order_acquire)) break;
					continue;
				}
				wait_state_done(state, false);
			}
			if (state.handle) {
				sync_context local_ctx;
				local_ctx.owner_pool = async::thread_pool::current();
				sync_context* const prev = active_sync_context;
				active_sync_context = &local_ctx;
				scope_exit restore{ [prev]() noexcept { active_sync_context = prev; } };
				local_ctx.add_ref();
				state.handle.promise().sync_ctx = &local_ctx;
				state.handle.resume();
				wait_state_done(state, true);
				wait_context_quiescent(local_ctx);
			} else {
				wait_state_done(state, false);
			}
			if (state.error) std::rethrow_exception(state.error);
		}
	}

	// @brief 惰性任务：首次 get() 求值并缓存结果，拷贝共享状态，then 链对称转移。
	export template <typename T>
	class lazy_task {
	public:
		using value_type = T;
	private:
		static_assert(std::copy_constructible<T>, "lazy_task<T>: T must be copy constructible");
		std::shared_ptr<detail::lazy_state<T>> state_;
		explicit lazy_task(std::shared_ptr<detail::lazy_state<T>> s) : state_(std::move(s)) {}

		friend struct detail::lazy_task_factory;
		template <typename U> friend std::shared_ptr<detail::stop_control> detail::task_stop_control(const lazy_task<U>&);
		template <typename U> friend std::shared_ptr<detail::lazy_state<U>> detail::task_state(const lazy_task<U>&);
		friend struct detail::stop_combiner;
		template <typename U> friend lazy_task<U> detail::wrap_state(std::shared_ptr<detail::lazy_state<U>>);
		template <typename X, typename U, typename Fn> friend lazy_task<U> detail::make_then_task(lazy_task<X>, Fn);

	public:
		template <typename Fn>
			requires std::invocable<Fn&> && std::same_as<std::invoke_result_t<Fn&>, T>
		explicit lazy_task(Fn&& fn) : state_(detail::make_task_state<T>(std::forward<Fn>(fn), nullptr)) {}

		lazy_task(const lazy_task&) = default;
		lazy_task& operator=(const lazy_task&) = default;
		lazy_task(lazy_task&&) noexcept = default;
		lazy_task& operator=(lazy_task&&) noexcept = default;

		T get() {
			aver::verify(state_ != nullptr, "lazy_task: get() called on an invalid (moved-from) task");
			detail::drive_lazy_state(*state_);
			return *state_->value;
		}
		[[nodiscard]] bool valid() const noexcept { return static_cast<bool>(state_); }
		[[nodiscard]] bool ready() const noexcept { return state_ && state_->is_done(); }

		template <typename Fn>
			requires std::invocable<Fn&, T> && (std::is_void_v<std::invoke_result_t<Fn&, T>> || std::copy_constructible<std::invoke_result_t<Fn&, T>>)
		auto then(Fn&& fn) -> lazy_task<std::invoke_result_t<Fn&, T>> {
			return detail::make_then_task<T, std::invoke_result_t<Fn&, T>>(*this, std::forward<Fn>(fn));
		}

		bool request_stop() noexcept {
			if (!state_ || !state_->stop) return false;
			try { return state_->stop->request(); } catch (...) { return false; }
		}
		[[nodiscard]] std::stop_token get_stop_token() const noexcept {
			return (state_ && state_->stop) ? state_->stop->token() : std::stop_token{};
		}
		[[nodiscard]] detail::lazy_awaiter<T> operator co_await() const noexcept { return detail::lazy_awaiter<T>{ state_ }; }
	};

	template <>
	class lazy_task<void> {
	public:
		using value_type = void;
	private:
		std::shared_ptr<detail::lazy_state<void>> state_;
		explicit lazy_task(std::shared_ptr<detail::lazy_state<void>> s) : state_(std::move(s)) {}

		friend struct detail::lazy_task_factory;
		template <typename U> friend std::shared_ptr<detail::stop_control> detail::task_stop_control(const lazy_task<U>&);
		template <typename U> friend std::shared_ptr<detail::lazy_state<U>> detail::task_state(const lazy_task<U>&);
		friend struct detail::stop_combiner;
		template <typename U> friend lazy_task<U> detail::wrap_state(std::shared_ptr<detail::lazy_state<U>>);
		template <typename X, typename U, typename Fn> friend lazy_task<U> detail::make_then_task(lazy_task<X>, Fn);

	public:
		template <typename Fn>
			requires std::invocable<Fn&> && std::same_as<std::invoke_result_t<Fn&>, void>
		explicit lazy_task(Fn&& fn) : state_(detail::make_task_state<void>(std::forward<Fn>(fn), nullptr)) {}

		lazy_task(const lazy_task&) = default;
		lazy_task& operator=(const lazy_task&) = default;
		lazy_task(lazy_task&&) noexcept = default;
		lazy_task& operator=(lazy_task&&) noexcept = default;

		void get() {
			aver::verify(state_ != nullptr, "lazy_task: get() called on an invalid (moved-from) task");
			detail::drive_lazy_state(*state_);
		}
		void wait() { get(); }
		[[nodiscard]] bool valid() const noexcept { return static_cast<bool>(state_); }
		[[nodiscard]] bool ready() const noexcept { return state_ && state_->is_done(); }

		template <typename Fn>
			requires std::invocable<Fn&> && (std::is_void_v<std::invoke_result_t<Fn&>> || std::copy_constructible<std::invoke_result_t<Fn&>>)
		auto then(Fn&& fn) -> lazy_task<std::invoke_result_t<Fn&>> {
			return detail::make_then_task<void, std::invoke_result_t<Fn&>>(*this, std::forward<Fn>(fn));
		}

		bool request_stop() noexcept {
			if (!state_ || !state_->stop) return false;
			try { return state_->stop->request(); } catch (...) { return false; }
		}
		[[nodiscard]] std::stop_token get_stop_token() const noexcept {
			return (state_ && state_->stop) ? state_->stop->token() : std::stop_token{};
		}
		[[nodiscard]] detail::lazy_awaiter<void> operator co_await() const noexcept { return detail::lazy_awaiter<void>{ state_ }; }
	};

	namespace detail {
		template <typename U> lazy_task<U> wrap_state(std::shared_ptr<lazy_state<U>> s) { return lazy_task<U>(std::move(s)); }
		template <typename T> std::shared_ptr<stop_control> task_stop_control(const lazy_task<T>& t) { return t.state_ ? t.state_->stop : nullptr; }
		template <typename T> std::shared_ptr<lazy_state<T>> task_state(const lazy_task<T>& t) { return t.state_; }
		template <typename T, typename Fn> lazy_task<T> lazy_task_factory::make(Fn&& fn, std::shared_ptr<stop_control> stop) {
			return wrap_state<T>(make_task_state<T>(std::forward<Fn>(fn), std::move(stop)));
		}

		template <typename T, typename U, typename Fn>
		coro_task<U> make_then_coro(std::optional<lazy_task<T>> upstream, Fn fn) {
			scope_exit reset_u{ [&upstream]() noexcept { upstream.reset(); } };
			if constexpr (std::is_void_v<T>) {
				co_await *upstream;
				upstream.reset();
				if constexpr (std::is_void_v<U>) { std::invoke(fn); co_return; }
				else { co_return std::invoke(fn); }
			} else {
				T value = co_await *upstream;
				upstream.reset();
				if constexpr (std::is_void_v<U>) { std::invoke(fn, std::move(value)); co_return; }
				else { co_return std::invoke(fn, std::move(value)); }
			}
		}

		template <typename T, typename U, typename Fn>
		lazy_task<U> make_then_task(lazy_task<T> upstream, Fn fn) {
			auto state = std::make_shared<lazy_state<U>>();
			state->stop = make_downstream_stop_control(upstream);
			auto handle = make_then_coro<T, U, Fn>(std::optional<lazy_task<T>>{ std::move(upstream) }, std::move(fn)).release();
			handle.promise().state = state.get();
			state->handle = handle;
			return wrap_state<U>(std::move(state));
		}

		template <typename T, typename Body>
		lazy_task<T> make_stop_task(Body&& body, const std::shared_ptr<std::stop_source>& source) {
			return lazy_task_factory::make<T>(std::forward<Body>(body), std::make_shared<stop_control>(source));
		}

		struct stop_combiner {
			std::shared_ptr<stop_control> control{ std::make_shared<stop_control>() };
			void add_leaf(const std::shared_ptr<std::stop_source>& leaf) { control->add_leaf(leaf, true); }
			template <typename Task> void add(Task task) {
				if (!task.state_ || !task.state_->stop) return;
				for (const auto& leaf : task.state_->stop->leaves) add_leaf(leaf);
			}
			[[nodiscard]] std::stop_token token() const noexcept { return control->token(); }
			bool request() noexcept { try { return control->request(); } catch (...) { return false; } }
		};

		template <typename T> struct is_lazy_task : std::false_type {};
		template <typename T> struct is_lazy_task<lazy_task<T>> : std::true_type {};
		template <typename T> inline constexpr bool is_lazy_task_v = is_lazy_task<std::decay_t<T>>::value;

		template <typename T, bool = is_lazy_task_v<T>> struct task_value { using type = void; };
		template <typename T> struct task_value<T, true> { using type = typename std::decay_t<T>::value_type; };
		template <typename T> using task_value_t = typename task_value<T>::type;

		template <typename T> struct nonvoid_slot { using type = std::tuple<T>; };
		template <> struct nonvoid_slot<void> { using type = std::tuple<>; };
		template <typename... Ts> using nonvoid_tuple_t = decltype(std::tuple_cat(std::declval<typename nonvoid_slot<Ts>::type>()...));

		template <typename... Tasks>
		struct when_all_result {
			static constexpr bool all_void = (std::is_void_v<task_value_t<Tasks>> && ...);
			using type = std::conditional_t<all_void, void, nonvoid_tuple_t<task_value_t<Tasks>...>>;
		};
		template <typename T> using variant_alt_t = std::conditional_t<std::is_void_v<T>, std::monostate, T>;
		template <typename... Tasks>
		struct when_any_result {
			static constexpr bool all_void = (std::is_void_v<task_value_t<Tasks>> && ...);
			using type = std::conditional_t<all_void, std::size_t, std::variant<std::monostate, variant_alt_t<task_value_t<Tasks>>...>>;
		};

		template <typename T> struct result_box { std::optional<value_storage_t<T>> value; std::exception_ptr error; };
		template <typename T> auto take_result(result_box<T>& b) {
			if constexpr (std::is_void_v<T>) return std::tuple<>{};
			else return std::tuple<T>(std::move(*b.value));
		}
		template <typename Boxes, std::size_t... Is>
		auto collect_results(Boxes& boxes, std::index_sequence<Is...>) {
			return std::tuple_cat(take_result(std::get<Is>(boxes))...);
		}

		inline async::thread_pool& default_combinator_pool() {
			const unsigned hc = std::thread::hardware_concurrency();
			static async::thread_pool pool(hc < 2 ? std::size_t{ 2 } : static_cast<std::size_t>(hc));
			return pool;
		}
		inline async::thread_pool& combinator_pool() {
			if (auto* cur = async::thread_pool::current()) return *cur;
			return default_combinator_pool();
		}

		inline constexpr std::size_t kNoWinner = static_cast<std::size_t>(-1);
		template <typename Result>
		struct any_shared_state { std::atomic<std::size_t> winner{ kNoWinner }; std::optional<Result> result; std::exception_ptr error; };

		template <bool IsAll, typename E, typename Adaptor>
		lazy_task<bool> make_quantifier_task(Adaptor adaptor, E& exec) {
			using traits = executor_traits<std::remove_cvref_t<E>>;
			auto source = std::make_shared<std::stop_source>();
			auto result = std::make_shared<std::atomic<bool>>(IsAll);
			return make_stop_task<bool>([adaptor = std::move(adaptor), exec = &exec, source, result]() mutable {
				if (traits::stop_requested(*exec)) throw std::runtime_error("executor: stopped before dispatch");
				dispatch_range(*exec, adaptor.range, [&pred = adaptor.pred, result, source](auto& el, std::stop_token tok) {
					constexpr bool short_val = !IsAll;
					if (result->load(std::memory_order_relaxed) == short_val) return;
					if (static_cast<bool>(invoke_element(pred, el, tok)) == short_val) {
						result->store(short_val, std::memory_order_relaxed);
						source->request_stop();
					}
				}, source);
				return result->load(std::memory_order_relaxed);
			}, std::move(source));
		}

		template <typename Task> std::shared_ptr<stop_combiner> make_stop_combiner_for(const Task& task) {
			auto c = std::make_shared<stop_combiner>();
			c->add(task);
			return c;
		}

		template <typename T>
		std::shared_ptr<stop_control> make_downstream_stop_control(const lazy_task<T>& upstream) {
			auto control = std::make_shared<stop_control>();
			if (auto uc = task_stop_control(upstream)) {
				for (const auto& leaf : uc->leaves) control->add_leaf(leaf, false);
			}
			return control;
		}

		// @brief 单等待者异步事件。
		class async_event {
		public:
			static constexpr std::uintptr_t kPending = 0;
			static constexpr std::uintptr_t kSignaled = 2;

			struct awaiter {
				async_event* event;
				async_waiter_node node;
				explicit awaiter(async_event& t) noexcept : event(&t) {}
				awaiter(const awaiter&) = delete;
				awaiter& operator=(const awaiter&) = delete;
				awaiter(awaiter&& o) noexcept : event(o.event) {}
				[[nodiscard]] bool await_ready() const noexcept { return event->word.load(std::memory_order_acquire) == kSignaled; }
				template <typename Promise>
				std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> parent) noexcept {
					sync_context* ctx = nullptr;
					if constexpr (requires(Promise& p) { p.sync_ctx; }) ctx = parent.promise().sync_ctx;
					node.handle = parent; node.context = ctx;
					node.phase.store(0, std::memory_order_release);
					std::uintptr_t w = event->word.load(std::memory_order_acquire);
					for (;;) {
						if (w == kSignaled) return parent;
						if (w == kPending) {
							if (event->word.compare_exchange_weak(w, reinterpret_cast<std::uintptr_t>(&node) | 1u,
								std::memory_order_acq_rel, std::memory_order_acquire)) break;
							continue;
						}
						return parent;
					}
					unsigned char exp = 0;
					if (node.phase.compare_exchange_strong(exp, 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
						return std::noop_coroutine();
					}
					return parent;
				}
				void await_resume() const noexcept {}
			};

			awaiter wait() noexcept { return awaiter{ *this }; }
			void signal() noexcept {
				std::uintptr_t w = word.load(std::memory_order_acquire);
				for (;;) {
					if (w == kSignaled) return;
					if (w == kPending) {
						if (word.compare_exchange_weak(w, kSignaled, std::memory_order_acq_rel, std::memory_order_acquire)) return;
						continue;
					}
					auto* node = reinterpret_cast<async_waiter_node*>(w & ~std::uintptr_t(1));
					if (word.compare_exchange_weak(w, kSignaled, std::memory_order_acq_rel, std::memory_order_acquire)) {
						if (node->phase.exchange(2, std::memory_order_acq_rel) == 1) {
							if (node->context) schedule_post(*node->context, &node->post_node, node->handle);
							else schedule_resume(node->resume_action, node->handle);
							flush_deferred_actions();
						}
						return;
					}
				}
			}
		private:
			std::atomic<std::uintptr_t> word{ kPending };
		};

		template <typename U, typename Task>
		coro_task<U> run_linked_task_coro(Task next, std::stop_token outer_token) {
			auto inner_ctrl = task_stop_control(next);
			std::unique_ptr<std::stop_callback<std::move_only_function<void()>>> link;
			if (inner_ctrl && outer_token.stop_possible()) {
				link = std::make_unique<std::stop_callback<std::move_only_function<void()>>>(
					outer_token, std::move_only_function<void()>([inner_ctrl]() noexcept {
						try { inner_ctrl->request(); } catch (...) {}
					}));
			}
			std::optional<Task> holder{ std::move(next) };
			scope_exit reset_n{ [&holder]() noexcept { holder.reset(); } };
			if constexpr (std::is_void_v<U>) { co_await *holder; holder.reset(); co_return; }
			else { U v = co_await *holder; holder.reset(); co_return std::move(v); }
		}

		template <typename T, typename E>
		coro_task<T> schedule_from_coro(lazy_task<T> upstream, E* exec) {
			using traits = executor_traits<std::remove_cvref_t<E>>;
			std::optional<lazy_task<T>> holder{ std::move(upstream) };
			scope_exit reset_u{ [&holder]() noexcept { holder.reset(); } };
			auto payload = std::make_shared<std::optional<value_storage_t<T>>>();
			auto failure = std::make_shared<std::exception_ptr>();
			try {
				if constexpr (std::is_void_v<T>) { co_await *holder; payload->emplace(); }
				else { payload->emplace(co_await *holder); }
			} catch (...) { *failure = std::current_exception(); }
			holder.reset();

			auto box = std::make_shared<result_box<T>>();
			auto event = std::make_shared<async_event>();
			if (!traits::submit(*exec, [box, event, payload, failure]() noexcept {
				box->error = *failure;
				if (!box->error && !std::is_void_v<T>) {
					try { box->value.emplace(std::move(**payload)); }
					catch (...) { box->error = std::current_exception(); }
				}
				event->signal();
			})) throw std::runtime_error("schedule_from: executor rejected work");
			co_await event->wait();
			if (box->error) std::rethrow_exception(box->error);
			if constexpr (std::is_void_v<T>) co_return;
			else co_return std::move(*box->value);
		}

		template <typename T, typename E>
		coro_task<T> transfer_coro(lazy_task<T> upstream, E* exec) {
			using traits = executor_traits<std::remove_cvref_t<E>>;
			if (traits::stop_requested(*exec)) throw std::runtime_error("transfer: executor stopped before dispatch");
			auto box = std::make_shared<result_box<T>>();
			auto event = std::make_shared<async_event>();
			if (!traits::submit(*exec, [u = std::move(upstream), box, event]() mutable noexcept {
				try {
					if constexpr (std::is_void_v<T>) u.get();
					else box->value.emplace(u.get());
				} catch (...) { box->error = std::current_exception(); }
				event->signal();
			})) throw std::runtime_error("transfer: executor rejected work");
			co_await event->wait();
			if (box->error) std::rethrow_exception(box->error);
			if constexpr (std::is_void_v<T>) co_return;
			else co_return std::move(*box->value);
		}

		template <bool IsVoid, typename Fn, typename T> struct let_value_result { using type = std::invoke_result_t<Fn&, T>; };
		template <typename Fn, typename T> struct let_value_result<true, Fn, T> { using type = std::invoke_result_t<Fn&>; };
		template <typename R> struct lazy_task_result;
		template <typename T> struct lazy_task_result<lazy_task<T>> { using type = T; };
		template <typename R> using lazy_task_result_t = typename lazy_task_result<std::decay_t<R>>::type;

		template <typename T, typename U, typename Fn>
		coro_task<U> let_value_coro(lazy_task<T> upstream, Fn fn, std::stop_token token) {
			std::optional<lazy_task<T>> holder{ std::move(upstream) };
			scope_exit reset_u{ [&holder]() noexcept { holder.reset(); } };
			if constexpr (std::is_void_v<T>) {
				co_await *holder; holder.reset();
				auto next = std::invoke(fn);
				if constexpr (std::is_void_v<U>) { co_await run_linked_task_coro<U>(std::move(next), token); co_return; }
				else { co_return co_await run_linked_task_coro<U>(std::move(next), token); }
			} else {
				T v = co_await *holder; holder.reset();
				auto next = std::invoke(fn, std::move(v));
				if constexpr (std::is_void_v<U>) { co_await run_linked_task_coro<U>(std::move(next), token); co_return; }
				else { co_return co_await run_linked_task_coro<U>(std::move(next), token); }
			}
		}

		template <typename T, typename Fn>
		coro_task<T> let_error_coro(lazy_task<T> upstream, Fn fn, std::stop_token token) {
			std::optional<lazy_task<T>> holder{ std::move(upstream) };
			scope_exit reset_u{ [&holder]() noexcept { holder.reset(); } };
			std::optional<value_storage_t<T>> val;
			std::exception_ptr err;
			try {
				if constexpr (std::is_void_v<T>) { co_await *holder; val.emplace(); }
				else { val.emplace(co_await *holder); }
			} catch (...) { err = std::current_exception(); }
			holder.reset();
			if (!err) {
				if constexpr (std::is_void_v<T>) co_return;
				else co_return std::move(*val);
			}
			auto next = std::invoke(fn, err);
			if constexpr (std::is_void_v<T>) { co_await run_linked_task_coro<T>(std::move(next), token); co_return; }
			else { co_return co_await run_linked_task_coro<T>(std::move(next), token); }
		}

		template <typename T, typename Fn>
		coro_task<T> let_stopped_coro(lazy_task<T> upstream, Fn fn, std::stop_token token) {
			std::optional<lazy_task<T>> holder{ std::move(upstream) };
			scope_exit reset_u{ [&holder]() noexcept { holder.reset(); } };
			std::optional<value_storage_t<T>> val;
			std::exception_ptr err;
			try {
				if constexpr (std::is_void_v<T>) { co_await *holder; val.emplace(); }
				else { val.emplace(co_await *holder); }
			} catch (...) { err = std::current_exception(); }
			holder.reset();
			if (token.stop_requested()) {
				auto next = std::invoke(fn);
				if constexpr (std::is_void_v<T>) { co_await run_linked_task_coro<T>(std::move(next), token); co_return; }
				else { co_return co_await run_linked_task_coro<T>(std::move(next), token); }
			}
			if (err) std::rethrow_exception(err);
			if constexpr (std::is_void_v<T>) co_return;
			else co_return std::move(*val);
		}

		template <typename Fn, typename T>
		void invoke_bulk(Fn& fn, std::size_t idx, [[maybe_unused]] T& val, std::stop_token tok) {
			if constexpr (std::is_void_v<T>) {
				if constexpr (std::invocable<Fn&, std::size_t, std::stop_token>) std::invoke(fn, idx, tok);
				else if constexpr (std::invocable<Fn&, std::size_t>) std::invoke(fn, idx);
				else static_assert(dependent_false_v<Fn>, "bulk callback must be fn(i) or fn(i, stop_token)");
			} else {
				if constexpr (std::invocable<Fn&, std::size_t, T&, std::stop_token>) std::invoke(fn, idx, val, tok);
				else if constexpr (std::invocable<Fn&, std::size_t, T&>) std::invoke(fn, idx, val);
				else static_assert(dependent_false_v<Fn>, "bulk callback must be fn(i, value) or fn(i, value, stop_token)");
			}
		}

		template <typename T, typename E, typename Fn>
		coro_task<T> bulk_coro(lazy_task<T> upstream, std::size_t count, Fn fn, E* exec, std::shared_ptr<std::stop_source> source) {
			std::optional<lazy_task<T>> holder{ std::move(upstream) };
			scope_exit reset_u{ [&holder]() noexcept { holder.reset(); } };
			std::optional<value_storage_t<T>> val;
			if constexpr (std::is_void_v<T>) { co_await *holder; val.emplace(); }
			else { val.emplace(co_await *holder); }
			holder.reset();
			if (count > 0) {
				parallel_dispatch_with_source(*exec, count, [&fn, &val](std::size_t s, std::size_t e, std::stop_token tok) {
					for (std::size_t i = s; i < e; ++i) {
						if (tok.stop_requested()) return;
						if constexpr (std::is_void_v<T>) {
							if constexpr (std::invocable<Fn&, std::size_t, std::stop_token>) std::invoke(fn, i, tok);
							else std::invoke(fn, i);
						} else {
							invoke_bulk(fn, i, *val, tok);
						}
					}
				}, source);
			}
			if constexpr (std::is_void_v<T>) co_return;
			else co_return std::move(*val);
		}

		template <typename T>
		void resume_task_root_once(const std::shared_ptr<lazy_state<T>>& state) noexcept {
			if (!state || !state->handle) return;
			std::uintptr_t exp = lazy_state<T>::kIdle;
			if (state->word.compare_exchange_strong(exp, lazy_state<T>::kRunning,
				std::memory_order_acq_rel, std::memory_order_acquire)) state->handle.resume();
		}

		template <typename E, typename T>
		void submit_task_async(E& exec, lazy_task<T> task) {
			auto st = task_state(task);
			if (!st) return;
			using traits = executor_traits<std::remove_cvref_t<E>>;
			if (!traits::submit(exec, [st]() noexcept { resume_task_root_once(st); })) resume_task_root_once(st);
		}

		template <typename E, typename T>
		void launch_detached_coro(E& exec, coro_task<T> coro) {
			auto st = std::make_shared<lazy_state<T>>();
			auto h = coro.release();
			h.promise().state = st.get();
			h.promise().self_owner = st;
			st->handle = h;
			using traits = executor_traits<std::remove_cvref_t<E>>;
			if (!traits::submit(exec, [st]() noexcept { resume_task_root_once(st); })) resume_task_root_once(st);
		}

		template <typename T>
		lazy_task<T> adopt_coro_task(coro_task<T> coro, std::shared_ptr<stop_control> stop) {
			auto st = std::make_shared<lazy_state<T>>();
			st->stop = std::move(stop);
			auto h = coro.release();
			h.promise().state = st.get();
			st->handle = h;
			return wrap_state<T>(std::move(st));
		}

		template <typename Tuple, typename Boxes, std::size_t I>
		struct collect_child_awaiter {
			using V = task_value_t<std::tuple_element_t<I, Tuple>>;
			Boxes& boxes;
			lazy_awaiter<V> inner;
			collect_child_awaiter(Tuple& tuple, Boxes& b) noexcept : boxes(b), inner(std::get<I>(tuple).operator co_await()) {}
			collect_child_awaiter(const collect_child_awaiter&) = delete;
			collect_child_awaiter& operator=(const collect_child_awaiter&) = delete;
			collect_child_awaiter(collect_child_awaiter&&) = default;
			bool await_ready() { return inner.await_ready(); }
			template <typename P> std::coroutine_handle<> await_suspend(std::coroutine_handle<P> p) noexcept { return inner.await_suspend(p); }
			void await_resume() noexcept {
				try {
					if constexpr (std::is_void_v<V>) inner.await_resume();
					else std::get<I>(boxes).value.emplace(inner.await_resume());
				} catch (...) { std::get<I>(boxes).error = std::current_exception(); }
				inner.state.reset();
			}
		};

		template <typename Tuple, typename Boxes, std::size_t... Is>
		coro_task<void> collect_children_fold(Tuple& children, Boxes& boxes, std::index_sequence<Is...>) {
			((co_await collect_child_awaiter<Tuple, Boxes, Is>(children, boxes)), ...);
			co_return;
		}

		template <typename ResultType, typename... Tasks>
		coro_task<ResultType> when_all_coro(std::tuple<Tasks...> children) {
			using Tuple = std::tuple<Tasks...>;
			using Boxes = std::tuple<result_box<task_value_t<Tasks>>...>;
			auto boxes = std::make_shared<Boxes>();
			std::optional<Tuple> holder{ std::move(children) };
			scope_exit rel{ [&holder]() noexcept { holder.reset(); } };
			auto& pool = combinator_pool();
			std::apply([&pool](auto&... c) { (submit_task_async(pool, c), ...); }, *holder);
			co_await collect_children_fold(*holder, *boxes, std::make_index_sequence<sizeof...(Tasks)>{});
			holder.reset();

			std::exception_ptr err;
			[&]<std::size_t... Is>(std::index_sequence<Is...>) {
				((void)(!err && (err = std::get<Is>(*boxes).error, false)), ...);
			}(std::make_index_sequence<sizeof...(Tasks)>{});
			if (err) std::rethrow_exception(err);
			if constexpr (std::is_void_v<ResultType>) co_return;
			else co_return collect_results(*boxes, std::make_index_sequence<sizeof...(Tasks)>{});
		}

		template <std::size_t I, typename Result, typename Task, typename Shared, typename StopInfo>
		coro_task<void> when_any_watch_coro(Task child, std::shared_ptr<Shared> shared,
			std::shared_ptr<lazy_state<void>> gate_state, std::shared_ptr<StopInfo> stop_info) {
			using V = task_value_t<Task>;
			if (shared->winner.load(std::memory_order_acquire) != kNoWinner) co_return;
			std::optional<Result> local;
			std::exception_ptr err;
			try {
				if constexpr (std::is_void_v<V>) {
					co_await child;
					if constexpr (std::is_same_v<Result, std::size_t>) local.emplace(I);
					else local.emplace(std::in_place_index<I + 1>, std::monostate{});
				} else {
					V v = co_await child;
					if constexpr (std::is_same_v<Result, std::size_t>) local.emplace(I);
					else local.emplace(std::in_place_index<I + 1>, std::move(v));
				}
			} catch (...) { err = std::current_exception(); }

			std::size_t exp = kNoWinner;
			if (shared->winner.compare_exchange_strong(exp, I, std::memory_order_acq_rel)) {
				if (local) {
					try { shared->result.emplace(std::move(*local)); }
					catch (...) { err = std::current_exception(); }
				}
				shared->error = err;
				try { stop_info->request(); } catch (...) {}
				signal_gate_state(*gate_state);
			}
			co_return;
		}

		template <typename Result, typename... Tasks>
		coro_task<Result> when_any_coro(std::tuple<Tasks...> children, std::shared_ptr<stop_combiner> stop_info) {
			auto shared = std::make_shared<any_shared_state<Result>>();
			auto gate_state = std::make_shared<lazy_state<void>>();
			gate_state->word.store(lazy_state<void>::kRunning, std::memory_order_release);
			lazy_task<void> gate = wrap_state<void>(gate_state);
			std::optional<std::tuple<Tasks...>> holder{ std::move(children) };
			scope_exit rel{ [&holder]() noexcept { holder.reset(); } };
			auto& pool = combinator_pool();
			[&]<std::size_t... Is>(std::index_sequence<Is...>) {
				(launch_detached_coro(pool, when_any_watch_coro<Is, Result>(std::get<Is>(*holder), shared, gate_state, stop_info)), ...);
			}(std::make_index_sequence<sizeof...(Tasks)>{});
			holder.reset();
			co_await gate;
			if (shared->error) std::rethrow_exception(shared->error);
			co_return std::move(*shared->result);
		}
	}

	template <typename Range, typename Fn> struct for_each_adaptor { Range range; Fn fn; };
	template <typename Range, typename Pred> struct all_adaptor { Range range; Pred pred; };
	template <typename Range, typename Pred> struct any_adaptor { Range range; Pred pred; };

	export template <typename Range, typename Fn> [[nodiscard]] auto for_each(Range&& r, Fn&& fn) {
		return for_each_adaptor<Range, std::decay_t<Fn>>{ std::forward<Range>(r), std::forward<Fn>(fn) };
	}
	export template <typename Range, typename Pred> [[nodiscard]] auto all(Range&& r, Pred&& p) {
		return all_adaptor<Range, std::decay_t<Pred>>{ std::forward<Range>(r), std::forward<Pred>(p) };
	}
	export template <typename Range, typename Pred> [[nodiscard]] auto any(Range&& r, Pred&& p) {
		return any_adaptor<Range, std::decay_t<Pred>>{ std::forward<Range>(r), std::forward<Pred>(p) };
	}

	export template <typename Range, typename Fn, executor E>
	auto operator|(for_each_adaptor<Range, Fn> adaptor, E& exec) -> lazy_task<void> {
		using traits = executor_traits<std::remove_cvref_t<E>>;
		auto source = std::make_shared<std::stop_source>();
		return detail::make_stop_task<void>([adaptor = std::move(adaptor), exec = &exec, source]() mutable {
			if (traits::stop_requested(*exec)) throw std::runtime_error("executor: stopped before dispatch");
			detail::dispatch_range(*exec, adaptor.range, [&fn = adaptor.fn](auto& el, std::stop_token tok) {
				detail::invoke_element(fn, el, tok);
			}, source);
		}, std::move(source));
	}
	export template <typename Range, typename Pred, executor E>
	auto operator|(all_adaptor<Range, Pred> adaptor, E& exec) -> lazy_task<bool> {
		return detail::make_quantifier_task<true>(std::move(adaptor), exec);
	}
	export template <typename Range, typename Pred, executor E>
	auto operator|(any_adaptor<Range, Pred> adaptor, E& exec) -> lazy_task<bool> {
		return detail::make_quantifier_task<false>(std::move(adaptor), exec);
	}

	export template <typename... Tasks>
	auto when_all(Tasks&&... tasks) {
		static_assert(sizeof...(Tasks) > 0 && (detail::is_lazy_task_v<Tasks> && ...));
		using R = typename detail::when_all_result<Tasks...>::type;
		auto children = std::tuple<std::decay_t<Tasks>...>(std::forward<Tasks>(tasks)...);
		auto stop_info = std::make_shared<detail::stop_combiner>();
		std::apply([&](const auto&... c) { (stop_info->add(c), ...); }, children);
		return detail::adopt_coro_task<R>(detail::when_all_coro<R>(std::move(children)), stop_info->control);
	}
	export template <typename... Tasks>
	auto when_any(Tasks&&... tasks) {
		static_assert(sizeof...(Tasks) > 0 && (detail::is_lazy_task_v<Tasks> && ...));
		using R = typename detail::when_any_result<Tasks...>::type;
		auto children = std::tuple<std::decay_t<Tasks>...>(std::forward<Tasks>(tasks)...);
		auto stop_info = std::make_shared<detail::stop_combiner>();
		std::apply([&](const auto&... c) { (stop_info->add(c), ...); }, children);
		auto ctrl = stop_info->control;
		return detail::adopt_coro_task<R>(detail::when_any_coro<R>(std::move(children), std::move(stop_info)), std::move(ctrl));
	}
	export template <typename... Tasks>
	auto when_any_index(Tasks&&... tasks) -> lazy_task<std::size_t> {
		static_assert(sizeof...(Tasks) > 0 && (detail::is_lazy_task_v<Tasks> && ...));
		auto children = std::tuple<std::decay_t<Tasks>...>(std::forward<Tasks>(tasks)...);
		auto stop_info = std::make_shared<detail::stop_combiner>();
		std::apply([&](const auto&... c) { (stop_info->add(c), ...); }, children);
		auto ctrl = stop_info->control;
		return detail::adopt_coro_task<std::size_t>(detail::when_any_coro<std::size_t>(std::move(children), std::move(stop_info)), std::move(ctrl));
	}

	export template <typename T, typename E> requires executor<std::remove_cvref_t<E>>
	[[nodiscard]] lazy_task<T> schedule_from(lazy_task<T> upstream, E& exec) {
		auto c = detail::make_stop_combiner_for(upstream);
		return detail::adopt_coro_task<T>(detail::schedule_from_coro<T, E>(std::move(upstream), &exec), c->control);
	}
	export template <typename T, typename E> requires executor<std::remove_cvref_t<E>>
	[[nodiscard]] lazy_task<T> continues_on(lazy_task<T> upstream, E& exec) { return schedule_from(std::move(upstream), exec); }
	export template <typename T, typename E> requires executor<std::remove_cvref_t<E>>
	[[nodiscard]] lazy_task<T> transfer(lazy_task<T> upstream, E& exec) {
		auto c = detail::make_stop_combiner_for(upstream);
		return detail::adopt_coro_task<T>(detail::transfer_coro<T, E>(std::move(upstream), &exec), c->control);
	}
	export template <typename T, typename E> requires executor<std::remove_cvref_t<E>>
	[[nodiscard]] lazy_task<T> starts_on(lazy_task<T> upstream, E& exec) { return transfer(std::move(upstream), exec); }

	export template <typename T, typename Fn>
		requires (std::is_void_v<T> ? std::invocable<Fn&> : std::invocable<Fn&, T>)
	[[nodiscard]] auto let_value(lazy_task<T> upstream, Fn&& fn) {
		using fn_t = std::decay_t<Fn>;
		using res_task = typename detail::let_value_result<std::is_void_v<T>, fn_t, T>::type;
		static_assert(detail::is_lazy_task_v<res_task>);
		using U = detail::lazy_task_result_t<res_task>;
		auto c = detail::make_stop_combiner_for(upstream);
		return detail::adopt_coro_task<U>(detail::let_value_coro<T, U, fn_t>(std::move(upstream), std::forward<Fn>(fn), c->token()), c->control);
	}
	export template <typename T, typename Fn> requires std::invocable<Fn&, std::exception_ptr>
	[[nodiscard]] lazy_task<T> let_error(lazy_task<T> upstream, Fn&& fn) {
		auto c = detail::make_stop_combiner_for(upstream);
		return detail::adopt_coro_task<T>(detail::let_error_coro<T, std::decay_t<Fn>>(std::move(upstream), std::forward<Fn>(fn), c->token()), c->control);
	}
	export template <typename T, typename Fn> requires std::invocable<Fn&>
	[[nodiscard]] lazy_task<T> let_stopped(lazy_task<T> upstream, Fn&& fn) {
		auto c = detail::make_stop_combiner_for(upstream);
		return detail::adopt_coro_task<T>(detail::let_stopped_coro<T, std::decay_t<Fn>>(std::move(upstream), std::forward<Fn>(fn), c->token()), c->control);
	}

	export template <typename T, typename Fn> requires std::invocable<Fn&, std::exception_ptr>
	[[nodiscard]] lazy_task<T> upon_error(lazy_task<T> upstream, Fn&& fn) {
		return let_error(std::move(upstream), [f = std::forward<Fn>(fn)](std::exception_ptr e) mutable {
			return lazy_task<T>([f, e]() mutable { return std::invoke(f, e); });
		});
	}
	export template <typename T, typename Fn> requires std::invocable<Fn&>
	[[nodiscard]] lazy_task<T> upon_stopped(lazy_task<T> upstream, Fn&& fn) {
		return let_stopped(std::move(upstream), [f = std::forward<Fn>(fn)]() mutable {
			return lazy_task<T>([f]() mutable { return std::invoke(f); });
		});
	}

	export template <typename T> [[nodiscard]] lazy_task<T> split(lazy_task<T> task) { return task; }

	export template <typename T, typename Fn, typename E> requires executor<std::remove_cvref_t<E>>
	[[nodiscard]] lazy_task<T> bulk(lazy_task<T> upstream, std::size_t count, Fn&& fn, E& exec) {
		auto src = std::make_shared<std::stop_source>();
		auto c = detail::make_stop_combiner_for(upstream);
		c->control->add_leaf(src, true);
		return detail::adopt_coro_task<T>(detail::bulk_coro<T, E, std::decay_t<Fn>>(std::move(upstream), count, std::forward<Fn>(fn), &exec, src), c->control);
	}
	export template <typename T, typename Fn>
	[[nodiscard]] lazy_task<T> bulk(lazy_task<T> upstream, std::size_t count, Fn&& fn) {
		return bulk(std::move(upstream), count, std::forward<Fn>(fn), detail::combinator_pool());
	}

	export template <typename T, typename E> requires executor<std::remove_cvref_t<E>>
	bool start_on(lazy_task<T> task, E& exec) noexcept {
		using traits = executor_traits<std::remove_cvref_t<E>>;
		try {
			return traits::submit(exec, [t = std::move(task)]() mutable noexcept { try { t.get(); } catch (...) {} });
		} catch (...) { return false; }
	}

	// @brief P2300 桥接：把 lazy_task<T> 转为 exec::sender。
	export template <typename T>
	struct lazy_task_sender {
		using sender_concept = exec::sender_t;
		using completion_signatures = std::conditional_t<std::is_void_v<T>,
			exec::completion_signatures<exec::set_value_t(), exec::set_error_t(std::exception_ptr), exec::set_stopped_t()>,
			exec::completion_signatures<exec::set_value_t(T), exec::set_error_t(std::exception_ptr), exec::set_stopped_t()>>;
		lazy_task<T> task;

		template <typename R>
		struct op {
			using operation_state_concept = exec::operation_state_t;
			lazy_task<T> task;
			[[no_unique_address]] R rcvr;
			void start() noexcept {
				if (exec::get_stop_token(exec::get_env(rcvr)).stop_requested()) {
					exec::set_stopped(std::move(rcvr));
					return;
				}
				try {
					if constexpr (std::is_void_v<T>) { task.get(); exec::set_value(std::move(rcvr)); }
					else { exec::set_value(std::move(rcvr), task.get()); }
				} catch (...) { exec::set_error(std::move(rcvr), std::current_exception()); }
			}
		};
		template <exec::receiver R> auto connect(R&& r) && { return op<std::decay_t<R>>{ std::move(task), std::forward<R>(r) }; }
		template <exec::receiver R> auto connect(R&& r) const& { return op<std::decay_t<R>>{ task, std::forward<R>(r) }; }
	};

	export template <typename T>
	[[nodiscard]] auto as_sender(lazy_task<T> task) { return lazy_task_sender<T>{ std::move(task) }; }

	// @brief P2300 桥接：把任意 exec::sender 包装为 lazy_task。
	export template <exec::sender S>
	[[nodiscard]] auto from_sender(S&& sndr) {
		using val_t = typename exec::detail::first_value_tuple<exec::completion_signatures_of_t<S, exec::empty_env>>::type;
		using T = std::conditional_t<std::tuple_size_v<val_t> == 0, void,
			std::conditional_t<std::tuple_size_v<val_t> == 1,
				std::tuple_element_t<0, std::conditional_t<std::tuple_size_v<val_t> == 0, std::tuple<std::monostate>, val_t>>,
				val_t>>;
		return lazy_task<T>([s = std::forward<S>(sndr)]() mutable -> T {
			auto opt = exec::sync_wait(std::move(s));
			if (!opt) throw std::runtime_error("from_sender: sender stopped");
			if constexpr (std::tuple_size_v<val_t> == 0) return;
			else if constexpr (std::tuple_size_v<val_t> == 1) return std::get<0>(std::move(*opt));
			else return std::move(*opt);
		});
	}
} // namespace common

namespace Test {
namespace lazy {
// @brief 带超时的同步测试执行器：完成信号量 + try_acquire_until 阻塞到期等待，超时返回 false（避免卡死测试进程）。
template <typename Fn>
bool run_with_timeout_ms(std::chrono::milliseconds timeout, Fn&& fn) {
	struct timeout_state {
		std::binary_semaphore done{ 0 };
		std::exception_ptr error;
	};
	auto state = std::make_shared<timeout_state>();
	std::thread worker([state, callable = std::forward<Fn>(fn)]() mutable {
		try {
			callable();
		}
		catch (...) {
			state->error = std::current_exception();
		}
		state->done.release();
	});
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (!state->done.try_acquire_until(deadline)) {
		if (std::chrono::steady_clock::now() >= deadline) {
			worker.detach();
			return false;
		}
	}
	worker.join();
	if (state->error) {
		return false;
	}
	return true;
}

// @brief lazy_task 基础：惰性、缓存、拷贝、并发 get、void 特化。
void test_lazy_task_core() {
	std::atomic<int> runs{ 0 };
	common::lazy_task<int> task([&runs] {
		runs.fetch_add(1);
		return 21;
	});
	aver::verify(task.valid(), "lazy_task valid() 恒为 true");
	aver::verify(!task.ready(), "get() 前 ready() 为 false");
	aver::verify(runs.load() == 0, "构造 lazy_task 不执行回调");

	common::lazy_task<int> copy = task;
	aver::verify(task.get() == 21 && copy.get() == 21, "lazy_task 拷贝共享同一结果");
	aver::verify(task.ready() && copy.ready(), "get() 后 ready() 为 true");
	aver::verify(task.get() == 21, "多次 get() 返回缓存结果");
	aver::verify(runs.load() == 1, "lazy_task 回调只执行一次");
	aver::verify(!task.request_stop(), "普通 lazy_task 无 stop_source，request_stop 为 false");
	aver::verify(!task.get_stop_token().stop_possible(), "普通 lazy_task 的 stop_token 为空");

	std::atomic<int> shared_runs{ 0 };
	common::lazy_task<int> shared([&shared_runs] {
		shared_runs.fetch_add(1);
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		return 7;
	});
	std::array<int, 3> concurrently{};
	std::vector<std::thread> readers;
	for (std::size_t i = 0; i < concurrently.size(); ++i) {
		readers.emplace_back([&shared, &concurrently, i] {
			concurrently[i] = shared.get();
		});
	}
	for (auto& reader : readers) {
		reader.join();
	}
	aver::verify(concurrently[0] == 7 && concurrently[1] == 7 && concurrently[2] == 7,
		"多线程并发 get() 得到一致结果");
	aver::verify(shared_runs.load() == 1, "并发 get() 仍只执行一次");

	std::atomic<int> void_runs{ 0 };
	common::lazy_task<void> void_task([&void_runs] { void_runs.fetch_add(1); });
	common::lazy_task<int> movable([] { return 4; });
	common::lazy_task<int> moved = std::move(movable);
	aver::verify(!movable.valid() && !movable.ready(),
		"moved-from lazy_task valid()/ready() 为 false");
	aver::verify(moved.valid() && moved.get() == 4, "移动后 lazy_task 正常求值");
	common::lazy_task<void> movable_void([] {});
	common::lazy_task<void> moved_void = std::move(movable_void);
	aver::verify(!movable_void.valid(), "void moved-from lazy_task valid() 为 false");
	moved_void.get();

	aver::verify(!void_task.ready(), "void lazy_task get() 前 ready 为 false");
	void_task.get();
	void_task.wait();
	void_task.get();
	aver::verify(void_runs.load() == 1, "void get()/wait() 等价且只执行一次");
	aver::verify(void_task.ready(), "void get() 后 ready 为 true");

	std::atomic<int> then_base_runs{ 0 };
	std::atomic<int> then_calls{ 0 };
	common::lazy_task<void> then_base([&then_base_runs] { then_base_runs.fetch_add(1); });
	aver::verify(then_base_runs.load() == 0, "void 任务构造不执行");
	then_base.get();
	aver::verify(then_base_runs.load() == 1, "void 上游 get 执行一次");
	auto void_then = then_base.then([&then_calls] {
		then_calls.fetch_add(1);
		return 5;
	});
	aver::verify(!void_then.ready(), "void then 未求值前 ready 为 false");
	aver::verify(void_then.get() == 5 && void_then.get() == 5, "void then 返回值并缓存");
	aver::verify(then_base_runs.load() == 1, "已求值的上游在 then 中不重复执行");
	aver::verify(then_calls.load() == 1, "void then 回调只执行一次");
}

// @brief then 链、异常传播与异常缓存。
void test_lazy_task_then_and_exceptions() {
	std::atomic<int> base_runs{ 0 };
	std::atomic<int> first_runs{ 0 };
	std::atomic<int> second_runs{ 0 };
	common::lazy_task<int> base([&base_runs] {
		base_runs.fetch_add(1);
		return 2;
	});
	auto chain = base
		.then([&first_runs](int value) {
			first_runs.fetch_add(1);
			return value * 10;
		})
		.then([&second_runs](int value) {
			second_runs.fetch_add(1);
			return value + 5;
		});
	aver::verify(base_runs.load() == 0 && first_runs.load() == 0 && second_runs.load() == 0,
		"then 链构造不执行任何回调");
	aver::verify(!chain.ready(), "then 链未求值前 ready 为 false");
	aver::verify(chain.get() == 25 && chain.get() == 25, "then 链结果正确且缓存");
	aver::verify(base_runs.load() == 1 && first_runs.load() == 1 && second_runs.load() == 1,
		"then 链每段只执行一次");

	std::atomic<int> then_calls{ 0 };
	common::lazy_task<int> failing([]() -> int {
		throw std::runtime_error("upstream fail");
	});
	auto after_fail = failing.then([&then_calls](int value) {
		then_calls.fetch_add(1);
		return value;
	});
	bool caught = false;
	try {
		after_fail.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught && then_calls.load() == 0, "上游异常时 then 的 Fn 不执行");
	caught = false;
	try {
		after_fail.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught && then_calls.load() == 0, "then 缓存上游异常并重抛");

	common::lazy_task<int> ok([] { return 1; });
	common::lazy_task<int> after_throw = ok.then([](int) -> int {
		throw std::logic_error("then fail");
	});
	bool then_threw = false;
	try {
		after_throw.get();
	}
	catch (const std::logic_error&) {
		then_threw = true;
	}
	aver::verify(then_threw, "then 的 Fn 抛异常经 get 重抛");
	bool thrown_again = false;
	try {
		after_throw.get();
	}
	catch (const std::logic_error&) {
		thrown_again = true;
	}
	aver::verify(thrown_again, "then 的异常被缓存");
	aver::verify(ok.get() == 1, "then 抛异常不影响上游缓存");
}

// @brief 测试用范围：记录拷贝次数 / 禁止拷贝，验证 adaptor 整体移动。
struct counted_range {
	std::vector<int> data;
	static inline int copies = 0;
	explicit counted_range(std::vector<int> values) : data(std::move(values)) {}
	counted_range(const counted_range& other) : data(other.data) { ++copies; }
	counted_range(counted_range&&) noexcept = default;
	auto begin() { return data.begin(); }
	auto end() { return data.end(); }
};

struct move_only_range {
	std::vector<int> data;
	explicit move_only_range(std::vector<int> values) : data(std::move(values)) {}
	move_only_range(const move_only_range&) = delete;
	move_only_range& operator=(const move_only_range&) = delete;
	move_only_range(move_only_range&&) noexcept = default;
	auto begin() { return data.begin(); }
	auto end() { return data.end(); }
};

// @brief 三个 adaptor：基本语义、空范围、forward 范围与惰性绑定。
void test_adaptors_basic() {
	std::vector<int> values{ 1, 2, 3, 4, 5 };
	std::atomic<int> calls{ 0 };
	auto adaptor = common::for_each(values, [&calls](int& value) {
		value += 10;
		calls.fetch_add(1);
	});
	aver::verify(calls.load() == 0, "for_each 构造不执行回调");
	aver::verify(values[0] == 1, "for_each 构造不修改元素");

	async::thread_pool pool(4);
	auto bound = std::move(adaptor) | pool;
	aver::verify(calls.load() == 0, "operator| 绑定时不执行回调");
	aver::verify(values[0] == 1, "operator| 绑定时不修改元素");
	bound.get();
	int total = 0;
	for (int value : values) {
		total += value;
	}
	aver::verify(calls.load() == 5, "for_each 每个元素调用一次");
	aver::verify(total == 65, "for_each 可原地修改元素");
	bound.get();
	aver::verify(calls.load() == 5, "for_each 多次 get() 复用缓存不重复执行");

	std::vector<int> empty;
	std::atomic<int> empty_calls{ 0 };
	auto empty_task = common::for_each(empty, [&empty_calls](int) { empty_calls.fetch_add(1); }) | pool;
	aver::verify(empty_calls.load() == 0, "空范围 for_each 绑定前不执行");
	empty_task.get();
	aver::verify(empty_calls.load() == 0, "空范围 for_each 无操作");

	auto empty_all = common::all(empty, [](int) { return false; }) | pool;
	auto empty_any = common::any(empty, [](int) { return true; }) | pool;
	aver::verify(empty_all.get() == true, "空范围 all 返回 true");
	aver::verify(empty_any.get() == false, "空范围 any 返回 false");

	std::vector<int> evens{ 2, 4, 6, 8 };
	auto all_true = common::all(evens, [](int value) { return (value % 2) == 0; }) | pool;
	auto all_false = common::all(evens, [](int value) { return value < 8; }) | pool;
	auto any_true = common::any(evens, [](int value) { return value == 6; }) | pool;
	auto any_false = common::any(evens, [](int value) { return value == 5; }) | pool;
	aver::verify(all_true.get() == true, "all 全真返回 true");
	aver::verify(all_false.get() == false, "all 含假返回 false");
	aver::verify(any_true.get() == true, "any 含真返回 true");
	aver::verify(any_false.get() == false, "any 全假返回 false");

	counted_range::copies = 0;
	auto counted_all = common::all(counted_range({ 1, 2, 3 }), [](int value) { return value > 0; });
	aver::verify((std::move(counted_all) | pool).get() && counted_range::copies == 0,
		"all | executor 移动范围不深拷贝");

	move_only_range move_only_values({ 1, 2, 3 });
	auto move_only_any = common::any(move_only_values, [](int value) { return value == 2; });
	aver::verify((move_only_any | pool).get(), "any | executor 支持不可拷贝左值范围");

	std::list<int> list_values{ 3, 1, 4, 1, 5 };
	std::atomic<long long> list_sum{ 0 };
	auto list_task = common::for_each(list_values, [&list_sum](const int& value) {
		list_sum.fetch_add(value);
	}) | pool;
	list_task.get();
	aver::verify(list_sum.load() == 14, "forward 范围(list) for_each 正确");
	aver::verify((common::all(list_values, [](int value) { return value > 0; }) | pool).get(),
		"forward 范围 all 正确");
	aver::verify((common::any(list_values, [](int value) { return value == 5; }) | pool).get(),
		"forward 范围 any 正确");
}

// @brief input-only 迭代器：istream_iterator / istreambuf_iterator 在 get() 时物化。
void test_adaptors_input_only() {
	async::thread_pool pool(4);

	std::istringstream numbers("1 2 3 4 5 6 7 8");
	std::ranges::subrange int_range{ std::istream_iterator<int>(numbers), std::istream_iterator<int>() };
	std::atomic<long long> sum{ 0 };
	std::atomic<int> count{ 0 };
	auto task = common::for_each(int_range, [&](int value) {
		sum.fetch_add(value);
		count.fetch_add(1);
	}) | pool;
	aver::verify(count.load() == 0, "input-only adaptor get() 前不调用回调");
	task.get();
	aver::verify(count.load() == 8 && sum.load() == 36, "istream_iterator for_each 正确");
	aver::verify(task.get_stop_token().stop_possible(), "adaptor 任务持有 stop_token");

	std::istringstream all_input("2 4 6 8");
	std::ranges::subrange all_range{ std::istream_iterator<int>(all_input), std::istream_iterator<int>() };
	aver::verify((common::all(all_range, [](int value) { return (value % 2) == 0; }) | pool).get(),
		"input-only all 正确");

	std::istringstream any_input("1 2 3");
	std::ranges::subrange any_range{ std::istream_iterator<int>(any_input), std::istream_iterator<int>() };
	aver::verify((common::any(any_range, [](int value) { return value == 2; }) | pool).get(),
		"input-only any 正确");

	std::istringstream chars("abc");
	std::ranges::subrange char_range{
		std::istreambuf_iterator<char>(chars), std::istreambuf_iterator<char>() };
	std::atomic<int> char_count{ 0 };
	auto char_task = common::for_each(char_range, [&](char) { char_count.fetch_add(1); }) | pool;
	char_task.get();
	aver::verify(char_count.load() == 3, "istreambuf_iterator for_each 正确");
}

// @brief all/any 短路、stop_token 贯穿与抢占式中断。
void test_short_circuit_and_stop_token() {
	async::thread_pool pool(4);

	std::vector<int> all_data(4000, 1);
	all_data[0] = 0;
	std::atomic<int> all_calls{ 0 };
	auto all_task = common::all(all_data, [&all_calls](int value) {
		all_calls.fetch_add(1);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
		return value != 0;
	}) | pool;
	aver::verify(!all_task.get(), "all 遇假短路返回 false");
	aver::verify(all_calls.load() <= 8, "all 短路后谓词调用次数远小于 n");
	aver::verify(all_task.get_stop_token().stop_requested(), "all 短路触发 stop_token");

	std::vector<int> any_data(4000, 0);
	any_data[0] = 5;
	std::atomic<int> any_calls{ 0 };
	auto any_task = common::any(any_data, [&any_calls](int value) {
		any_calls.fetch_add(1);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
		return value != 0;
	}) | pool;
	aver::verify(any_task.get(), "any 遇真短路返回 true");
	aver::verify(any_calls.load() <= 8, "any 短路后谓词调用次数远小于 n");
	aver::verify(any_task.get_stop_token().stop_requested(), "any 短路触发 stop_token");

	std::vector<int> timing_data(64, 1);
	const auto timing_start = std::chrono::steady_clock::now();
	const bool timing_result = (common::all(timing_data, [](int) {
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
		return true;
	}) | pool).get();
	const auto timing_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - timing_start).count();
	aver::verify(timing_result, "并行 all 全真返回 true");
	aver::verify(timing_elapsed < 280, "并行 all 显著快于串行 320ms");

	std::vector<int> token_data{ 1, 2, 3 };
	std::atomic<int> token_calls{ 0 };
	auto token_task = common::for_each(token_data, [&token_calls](int, std::stop_token token) {
		if (!token.stop_requested()) {
			token_calls.fetch_add(1);
		}
	}) | pool;
	token_task.get();
	aver::verify(token_calls.load() == 3, "for_each 回调可接收 stop_token");

	std::vector<int> preempt_data(512, 1);
	std::atomic<bool> started{ false };
	std::atomic<bool> observed_stop{ false };
	std::atomic<int> visits{ 0 };
	std::atomic<bool> stop_requested_ok{ false };
	async::thread_pool stop_pool(4);
	auto stoppable = common::for_each(preempt_data, [&](int, std::stop_token token) {
		visits.fetch_add(1, std::memory_order_relaxed);
		started.store(true, std::memory_order_release);
		for (int i = 0; i < 100; ++i) {
			if (token.stop_requested()) {
				observed_stop.store(true, std::memory_order_release);
				return;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	}) | stop_pool;
	std::thread stopper([&] {
		while (!started.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
		stop_requested_ok.store(stoppable.request_stop(), std::memory_order_release);
	});
	const auto stop_start = std::chrono::steady_clock::now();
	stoppable.get();
	const auto stop_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - stop_start).count();
	stopper.join();
	aver::verify(stop_requested_ok.load(), "外部 request_stop 返回 true");
	aver::verify(observed_stop.load(), "chunk 内回调检测到 stop_token 被触发");
	aver::verify(stop_elapsed < 150, "外部 stop 抢占后 get() 快速返回");
	aver::verify(visits.load() < 512, "外部 stop 后剩余元素不再访问");

	stoppable.request_stop();
	aver::verify(!stoppable.request_stop() || stoppable.get_stop_token().stop_requested(),
		"重复 request_stop 幂等且 token 保持停止");
}

// @brief exactly-once 与并发 get 缓存。
void test_exactly_once_and_shared_get() {
	async::thread_pool pool(4);
	constexpr int n = 10000;
	std::vector<int> values(static_cast<std::size_t>(n));
	for (int i = 0; i < n; ++i) {
		values[static_cast<std::size_t>(i)] = i;
	}
	std::atomic<int> calls{ 0 };
	std::atomic<long long> sum{ 0 };
	auto task = common::for_each(values, [&](int value) {
		calls.fetch_add(1, std::memory_order_relaxed);
		sum.fetch_add(value, std::memory_order_relaxed);
	}) | pool;
	auto copy = task;
	task.get();
	copy.get();
	task.get();
	const long long expected = 1LL * n * (n - 1) / 2;
	aver::verify(calls.load() == n, "for_each 每个元素恰好调用一次");
	aver::verify(sum.load() == expected, "for_each 并发累加结果精确");

	std::atomic<int> shared_calls{ 0 };
	std::vector<int> data(128, 1);
	auto shared_task = common::for_each(data, [&shared_calls](int) {
		shared_calls.fetch_add(1, std::memory_order_relaxed);
		std::this_thread::sleep_for(std::chrono::microseconds(200));
	}) | pool;
	auto shared_copy = shared_task;
	std::vector<std::thread> readers;
	for (int i = 0; i < 4; ++i) {
		readers.emplace_back([&] {
			shared_task.get();
			shared_copy.get();
		});
	}
	for (auto& reader : readers) {
		reader.join();
	}
	aver::verify(shared_calls.load() == 128, "并发 get 共享任务仍 each element exactly-once");
}

// @brief when_all：tuple/void/混合结果、异常不短路、stop 传播。
void test_when_all() {
	std::atomic<int> a_calls{ 0 };
	std::atomic<int> b_calls{ 0 };
	std::atomic<int> c_calls{ 0 };
	common::lazy_task<int> a([&a_calls] {
		a_calls.fetch_add(1);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		return 1;
	});
	common::lazy_task<int> b([&b_calls] {
		b_calls.fetch_add(1);
		return 2;
	});
	common::lazy_task<double> c([&c_calls] {
		c_calls.fetch_add(1);
		return 3.5;
	});
	auto all_tasks = common::when_all(a, b, c);
	static_assert(std::same_as<typename decltype(all_tasks)::value_type,
		std::tuple<int, int, double>>, "when_all tuple 类型");
	aver::verify(a_calls.load() == 0 && b_calls.load() == 0 && c_calls.load() == 0,
		"when_all 构造不执行子任务");
	aver::verify(!all_tasks.ready(), "when_all 未求值前 ready 为 false");
	auto results = all_tasks.get();
	aver::verify(std::get<0>(results) == 1 && std::get<1>(results) == 2
		&& std::get<2>(results) == 3.5, "when_all tuple 结果正确");
	auto results_again = all_tasks.get();
	aver::verify(std::get<0>(results_again) == 1 && std::get<1>(results_again) == 2
		&& std::get<2>(results_again) == 3.5, "when_all 结果缓存");
	aver::verify(a_calls.load() == 1 && b_calls.load() == 1 && c_calls.load() == 1,
		"when_all 子任务只执行一次");

	std::atomic<int> void_a_calls{ 0 };
	std::atomic<int> void_b_calls{ 0 };
	common::lazy_task<void> void_a([&void_a_calls] { void_a_calls.fetch_add(1); });
	common::lazy_task<void> void_b([&void_b_calls] { void_b_calls.fetch_add(1); });
	auto all_void = common::when_all(void_a, void_b);
	static_assert(std::same_as<typename decltype(all_void)::value_type, void>,
		"全 void when_all 返回 lazy_task<void>");
	aver::verify(void_a_calls.load() == 0 && void_b_calls.load() == 0,
		"全 void when_all 构造不执行");
	all_void.get();
	all_void.get();
	aver::verify(void_a_calls.load() == 1 && void_b_calls.load() == 1,
		"全 void when_all 只执行一次");

	std::atomic<int> mixed_void_calls{ 0 };
	common::lazy_task<void> mixed_void([&mixed_void_calls] { mixed_void_calls.fetch_add(1); });
	common::lazy_task<int> mixed_int([] { return 7; });
	common::lazy_task<std::string> mixed_str([] { return std::string("ok"); });
	auto mixed = common::when_all(mixed_void, mixed_int, mixed_str);
	static_assert(std::same_as<typename decltype(mixed)::value_type,
		std::tuple<int, std::string>>, "混合 when_all 跳过 void");
	auto mixed_result = mixed.get();
	aver::verify(std::get<0>(mixed_result) == 7 && std::get<1>(mixed_result) == "ok",
		"混合 when_all 结果正确");
	aver::verify(mixed_void_calls.load() == 1, "混合 when_all 执行 void 子任务");

	std::atomic<int> other_done{ 0 };
	common::lazy_task<int> bad([]() -> int {
		throw std::runtime_error("all boom");
	});
	common::lazy_task<void> after_bad([&other_done] {
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		other_done.fetch_add(1);
	});
	auto failing_all = common::when_all(bad, after_bad);
	bool caught = false;
	try {
		failing_all.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught && other_done.load() == 1, "when_all 异常不短路，等待全部完成并重抛");
	caught = false;
	try {
		failing_all.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught && other_done.load() == 1, "when_all 异常结果缓存");

	common::lazy_task<void> first_error([] { throw std::runtime_error("first"); });
	common::lazy_task<void> second_error([] { throw std::logic_error("second"); });
	auto ordered = common::when_all(first_error, second_error);
	bool got_first = false;
	try {
		ordered.get();
	}
	catch (const std::runtime_error&) {
		got_first = true;
	}
	catch (...) {
	}
	aver::verify(got_first, "when_all 按参数顺序重抛第一个异常");

	async::thread_pool pool(4);
	std::vector<int> stop_data{ 1, 2, 3 };
	auto stop_a = common::for_each(stop_data, [](int, std::stop_token) {}) | pool;
	auto stop_b = common::for_each(stop_data, [](int) {}) | pool;
	auto joined = common::when_all(stop_a, stop_b);
	aver::verify(!stop_a.get_stop_token().stop_requested()
		&& !stop_b.get_stop_token().stop_requested(), "when_all 构造不触发子任务 stop");
	aver::verify(joined.request_stop(), "when_all request_stop 返回 true");
	aver::verify(stop_a.get_stop_token().stop_requested()
		&& stop_b.get_stop_token().stop_requested(), "when_all stop 传播到所有子任务");
	aver::verify(joined.get_stop_token().stop_requested(), "when_all 组合 stop_token 已触发");

	auto linked_source = std::make_shared<std::stop_source>();
	auto linked_child = common::detail::make_stop_task<int>([] { return 1; }, linked_source);
	auto linked_all = common::when_all(linked_child);
	linked_source->request_stop();
	aver::verify(linked_all.get_stop_token().stop_requested(),
		"when_all 构造后上游 request_stop 仍传播到组合 token");
}

// @brief when_any / when_any_index：首个完成、variant 槽位、异常与 stop 抢占。
void test_when_any() {
	common::lazy_task<int> slow([] {
		std::this_thread::sleep_for(std::chrono::milliseconds(150));
		return 1;
	});
	common::lazy_task<int> fast([] { return 2; });
	auto any_task = common::when_any(slow, fast);
	using any_variant = std::variant<std::monostate, int, int>;
	static_assert(std::same_as<typename decltype(any_task)::value_type, any_variant>,
		"when_any variant 类型");
	const auto start = std::chrono::steady_clock::now();
	auto result = any_task.get();
	const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - start).count();
	aver::verify(result.index() == 2, "when_any 结果槽位对应最快任务");
	aver::verify(std::get<2>(result) == 2, "when_any 返回最快任务的值");
	aver::verify(elapsed < 100, "when_any 不等待慢任务完成");
	auto cached = any_task.get();
	aver::verify(cached.index() == 2 && std::get<2>(cached) == 2, "when_any 结果缓存");

	std::atomic<bool> gate{ false };
	common::lazy_task<void> void_slow([&gate] {
		while (!gate.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	});
	common::lazy_task<void> void_fast([&gate] {
		gate.store(true, std::memory_order_release);
	});
	auto void_any = common::when_any(void_slow, void_fast);
	static_assert(std::same_as<typename decltype(void_any)::value_type, std::size_t>,
		"全 void when_any 返回索引类型");
	aver::verify(void_any.get() == 1, "全 void when_any 返回最快任务索引");

	std::atomic<bool> index_gate{ false };
	common::lazy_task<int> index_slow([&index_gate] {
		while (!index_gate.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		return 10;
	});
	common::lazy_task<void> index_fast([&index_gate] {
		index_gate.store(true, std::memory_order_release);
	});
	auto index_task = common::when_any_index(index_slow, index_fast);
	static_assert(std::same_as<typename decltype(index_task)::value_type, std::size_t>,
		"when_any_index 返回 lazy_task<size_t>");
	aver::verify(index_task.get() == 1, "when_any_index 返回最快任务索引");

	std::atomic<bool> mixed_gate{ false };
	common::lazy_task<void> mixed_slow([&mixed_gate] {
		while (!mixed_gate.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	});
	common::lazy_task<int> mixed_fast([&mixed_gate] {
		mixed_gate.store(true, std::memory_order_release);
		return 42;
	});
	auto mixed_any = common::when_any(mixed_slow, mixed_fast);
	using mixed_variant = std::variant<std::monostate, std::monostate, int>;
	static_assert(std::same_as<typename decltype(mixed_any)::value_type, mixed_variant>,
		"含 void 的 when_any 槽位类型");
	auto mixed_result = mixed_any.get();
	aver::verify(mixed_result.index() == 2 && std::get<2>(mixed_result) == 42,
		"void 占槽位的 when_any 结果正确");

	std::atomic<bool> void_gate{ false };
	common::lazy_task<int> value_slow([&void_gate] {
		while (!void_gate.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		return 9;
	});
	common::lazy_task<void> value_fast([&void_gate] {
		void_gate.store(true, std::memory_order_release);
	});
	auto void_win = common::when_any(value_slow, value_fast);
	auto void_win_result = void_win.get();
	aver::verify(void_win_result.index() == 2
		&& std::is_same_v<std::decay_t<decltype(std::get<2>(void_win_result))>, std::monostate>,
		"void 任务获胜时对应槽位为 monostate");

	std::atomic<bool> boom_gate{ false };
	common::lazy_task<int> boom([&boom_gate]() -> int {
		boom_gate.store(true, std::memory_order_release);
		throw std::runtime_error("any boom");
	});
	common::lazy_task<int> sleeper([&boom_gate] {
		while (!boom_gate.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		return 3;
	});
	auto failing_any = common::when_any(boom, sleeper);
	bool caught = false;
	try {
		failing_any.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught, "when_any 首个完成任务抛异常时重抛");
	caught = false;
	try {
		failing_any.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught, "when_any 异常结果缓存");

	async::thread_pool pool(2);
	std::vector<int> loser_data(128, 1);
	std::atomic<int> loser_calls{ 0 };
	auto loser = common::for_each(loser_data, [&loser_calls](int, std::stop_token token) {
		loser_calls.fetch_add(1);
		for (int i = 0; i < 50 && !token.stop_requested(); ++i) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}) | pool;
	common::lazy_task<int> winner([] { return 7; });
	auto stop_any = common::when_any(loser, winner);
	auto stop_result = stop_any.get();
	aver::verify(stop_result.index() == 2 && std::get<2>(stop_result) == 7,
		"when_any 快速任务获胜");
	aver::verify(loser.get_stop_token().stop_requested(), "when_any 胜出后触发未完成子任务 stop");
	loser.get();

	std::vector<int> cancel_data{ 1, 2 };
	auto cancel_a = common::for_each(cancel_data, [](int) {}) | pool;
	auto cancel_b = common::for_each(cancel_data, [](int) {}) | pool;
	auto cancel_any = common::when_any(cancel_a, cancel_b);
	aver::verify(cancel_any.request_stop(), "when_any request_stop 返回 true");
	aver::verify(cancel_a.get_stop_token().stop_requested()
		&& cancel_b.get_stop_token().stop_requested(), "when_any stop 传播到所有子任务");
}

// @brief 异常安全：用户回调异常不触发 stop_pool，池仍可用。
void test_exception_safety() {
	async::thread_pool pool(4);
	std::vector<int> data{ 1, 2, 3, 4, 5 };
	auto task = common::for_each(data, [](int value) {
		if (value == 3) {
			throw std::runtime_error("element fail");
		}
	}) | pool;
	bool threw = false;
	try {
		task.get();
	}
	catch (const std::runtime_error&) {
		threw = true;
	}
	aver::verify(threw, "for_each 回调异常经 get 重抛");
	threw = false;
	try {
		task.get();
	}
	catch (const std::runtime_error&) {
		threw = true;
	}
	aver::verify(threw, "异常结果被缓存并重抛");
	aver::verify(!pool.stop_requested(), "回调异常不触发 exception_policy::stop_pool");
	aver::verify(pool.enqueue([] { return 9; }).get() == 9, "异常后线程池仍可提交任务");
	pool.wait_for_idle();
	const auto stats = pool.snapshot();
	aver::verify(stats.submitted == stats.completed, "异常后 wait_for_idle 无泄漏任务");

	async::thread_pool predicate_pool(4);
	auto bad_all = common::all(data, [](int value) -> bool {
		if (value == 2) {
			throw std::logic_error("pred fail");
		}
		return true;
	}) | predicate_pool;
	bool pred_threw = false;
	try {
		bad_all.get();
	}
	catch (const std::logic_error&) {
		pred_threw = true;
	}
	aver::verify(pred_threw && !predicate_pool.stop_requested(), "谓词异常传播且不停止线程池");

	async::thread_pool single(1, async::thread_pool::exception_policy::stop_pool);
	std::atomic<bool> caught_inside{ false };
	auto outer = single.enqueue([&] {
		std::vector<int> nested{ 1, 2, 3 };
		auto nested_task = common::for_each(nested, [](int value) {
			if (value == 2) {
				throw std::runtime_error("nested fail");
			}
		}) | single;
		try {
			nested_task.get();
		}
		catch (const std::runtime_error&) {
			caught_inside.store(true);
		}
	});
	outer.get();
	aver::verify(caught_inside.load(), "worker 内嵌套 get 抛异常被捕获");
	aver::verify(!single.stop_requested(), "嵌套异常不触发 stop_pool");
	single.wait_for_idle();
	aver::verify(single.enqueue([] { return 1; }).get() == 1, "单线程池嵌套异常后仍可用");
	single.wait_for_idle();
	const auto single_stats = single.snapshot();
	aver::verify(single_stats.submitted == single_stats.completed, "单线程池无任务泄漏");
}

// @brief async::thread_pool::current()、try_run_one() 与 worker-assist 死锁回归四个场景。
void test_worker_assist_and_deadlock() {
	aver::verify(async::thread_pool::current() == nullptr, "主线程 current() 为 nullptr");
	{
		async::thread_pool pool(1);
		auto current_ok = pool.enqueue([&pool] {
			return async::thread_pool::current() == &pool;
		});
		aver::verify(current_ok.get(), "worker 内 current() 返回所属线程池");
		aver::verify(async::thread_pool::current() == nullptr, "主线程 current() 仍为 nullptr");

		std::atomic<bool> release{ false };
		std::atomic<bool> blocker_started{ false };
		auto blocker = pool.enqueue([&release, &blocker_started] {
			blocker_started.store(true, std::memory_order_release);
			while (!release.load(std::memory_order_acquire)) {
				std::this_thread::yield();
			}
		});
		while (!blocker_started.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::atomic<bool> second_ran{ false };
		auto second = pool.enqueue([&second_ran] {
			second_ran.store(true, std::memory_order_release);
			return 42;
		});
		bool try_ok = false;
		for (int i = 0; i < 100000 && !try_ok; ++i) {
			try_ok = pool.try_run_one();
			if (!try_ok) {
				std::this_thread::yield();
			}
		}
		aver::verify(try_ok && second_ran.load(), "try_run_one 从队列取任务并执行");
		aver::verify(second.get() == 42, "try_run_one 执行的任务结果正确");
		release.store(true, std::memory_order_release);
		blocker.wait();
		pool.wait_for_idle();
	}

	// A. 1-worker 嵌套 get
	{
		auto pool = std::make_shared<async::thread_pool>(1);
		// 任务闭包只捕获裸指针（省一次 shared_ptr 引用计数）；即使闭包捕获 shared_ptr
		// 并持有最后一份引用，async::thread_pool 也已能在自身 worker 上安全析构（见场景 E）。
		auto* raw_pool = pool.get();
		std::atomic<long long> sum{ 0 };
		std::atomic<bool> finished{ false };
		const bool ok = run_with_timeout_ms(std::chrono::milliseconds(5000), [pool, raw_pool, &sum, &finished] {
			auto outer = pool->enqueue([raw_pool, &sum] {
				std::vector<int> data{ 1, 2, 3, 4, 5 };
				auto nested = common::for_each(data, [&sum](int value) {
					sum.fetch_add(value);
				}) | *raw_pool;
				nested.get();
			});
			outer.get();
			finished.store(true);
		});
		aver::verify(ok, "场景 A：1-worker 嵌套 get 无死锁");
		aver::verify(finished.load() && sum.load() == 15, "场景 A：嵌套结果正确");
		pool->wait_for_idle();
		const auto stats = pool->snapshot();
		aver::verify(stats.submitted == stats.completed, "场景 A：无泄漏任务");
	}

	// B. 4 worker 同时嵌套
	{
		auto pool = std::make_shared<async::thread_pool>(4);
		auto* raw_pool = pool.get();
		std::atomic<int> results{ 0 };
		const bool ok = run_with_timeout_ms(std::chrono::milliseconds(5000), [pool, raw_pool, &results] {
			std::vector<std::future<int>> futures;
			for (int t = 0; t < 4; ++t) {
				futures.push_back(pool->enqueue([raw_pool, t, &results] {
					std::vector<int> data{ 1, 2, 3, 4 };
					std::atomic<int> local{ 0 };
					auto nested = common::for_each(data, [&local](int value) {
						local.fetch_add(value);
					}) | *raw_pool;
					nested.get();
					results.fetch_add(local.load() == 10 ? 1 : 0);
					return t;
				}));
			}
			for (auto& future : futures) {
				future.get();
			}
		});
		aver::verify(ok, "场景 B：全 worker 同时嵌套无死锁");
		aver::verify(results.load() == 4, "场景 B：4 个嵌套结果正确");
		pool->wait_for_idle();
		const auto stats = pool->snapshot();
		aver::verify(stats.submitted == stats.completed, "场景 B：无泄漏任务");
	}

	// C. 嵌套深度 2
	{
		auto pool = std::make_shared<async::thread_pool>(1);
		auto* raw_pool = pool.get();
		std::atomic<long long> total{ 0 };
		const bool ok = run_with_timeout_ms(std::chrono::milliseconds(5000), [pool, raw_pool, &total] {
			auto outer = pool->enqueue([raw_pool, &total] {
				std::vector<int> outer_data{ 1, 2, 3, 4 };
				auto outer_task = common::for_each(outer_data, [raw_pool, &total](int value) {
					std::vector<int> inner_data{ value, value * 2 };
					std::atomic<int> inner_sum{ 0 };
					auto inner_task = common::for_each(inner_data, [&inner_sum](int item) {
						inner_sum.fetch_add(item);
					}) | *raw_pool;
					inner_task.get();
					total.fetch_add(inner_sum.load());
				}) | *raw_pool;
				outer_task.get();
			});
			outer.get();
		});
		aver::verify(ok, "场景 C：嵌套深度 2 无死锁");
		aver::verify(total.load() == 30, "场景 C：嵌套结果正确");
		pool->wait_for_idle();
		const auto stats = pool->snapshot();
		aver::verify(stats.submitted == stats.completed, "场景 C：无泄漏任务");
	}

	// D. 嵌套与普通 enqueue 混杂
	{
		auto pool = std::make_shared<async::thread_pool>(2);
		auto* raw_pool = pool.get();
		std::atomic<int> nested_done{ 0 };
		std::atomic<int> normal_done{ 0 };
		const bool ok = run_with_timeout_ms(std::chrono::milliseconds(5000),
			[pool, raw_pool, &nested_done, &normal_done] {
				auto nested_future = pool->enqueue([raw_pool, &nested_done] {
					std::vector<int> data(64, 1);
					auto nested = common::for_each(data, [&nested_done](int) {
						nested_done.fetch_add(1);
					}) | *raw_pool;
					nested.get();
				});
				std::thread submitter([raw_pool, &normal_done] {
					std::vector<std::future<int>> ordinary;
					for (int i = 0; i < 50; ++i) {
						ordinary.push_back(raw_pool->enqueue([&normal_done, i] {
							normal_done.fetch_add(1);
							return i;
						}));
					}
					for (int i = 0; i < 50; ++i) {
						if (ordinary[static_cast<std::size_t>(i)].get() != i) {
							normal_done.fetch_add(1000);
						}
					}
				});
				submitter.join();
				nested_future.get();
			});
		aver::verify(ok, "场景 D：嵌套与普通 enqueue 混杂无死锁");
		aver::verify(nested_done.load() == 64, "场景 D：嵌套任务完成");
		aver::verify(normal_done.load() == 50, "场景 D：普通任务全部完成");
		pool->wait_for_idle();
		const auto stats = pool->snapshot();
		aver::verify(stats.submitted == stats.completed, "场景 D：无泄漏任务");
	}

	// E. 任务闭包捕获 shared_ptr 且持有最后一份引用：句柄在池自身 worker 上析构也必须安全
	{
		struct release_probe {
			std::shared_ptr<async::thread_pool> holder;
			std::atomic<bool>* released;
			~release_probe() {
				holder.reset();  // 在 task 对象析构线程（此处为池自身 worker）释放最后一份 shared_ptr
				released->store(true, std::memory_order_release);
			}
		};
		std::atomic<bool> started{ false };
		std::atomic<bool> proceed{ false };
		std::atomic<bool> released{ false };
		auto pool = std::make_shared<async::thread_pool>(2);
		auto* raw = pool.get();
		release_probe probe{ pool, &released };
		auto future = raw->enqueue([probe = std::move(probe), &started, &proceed]() mutable {
			auto inner = probe.holder->enqueue([] { return 21; });
			started.store(true, std::memory_order_release);
			while (!proceed.load(std::memory_order_acquire)) {
				std::this_thread::yield();
			}
			return inner.get() * 2;
		});
		pool.reset();  // 主线程放手：闭包中的 holder 成为最后一份 shared_ptr
		while (!started.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		proceed.store(true, std::memory_order_release);
		aver::verify(future.get() == 42, "场景 E：闭包自持 async::thread_pool 并嵌套提交结果正确");
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!released.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::yield();
		}
		aver::verify(released.load(std::memory_order_acquire), "场景 E：最后一份 shared_ptr 在 worker 上安全释放");
	}
}

// @brief 组合嵌套：when_all(when_any(a, b), c) 与 then 链。
void test_composition_nested() {
	async::thread_pool pool(4);
	std::atomic<int> adaptor_calls{ 0 };
	std::vector<int> data{ 1, 2, 3 };
	auto a = common::for_each(data, [&adaptor_calls](int) {
		adaptor_calls.fetch_add(1);
	}) | pool;
	auto b = common::lazy_task<int>([&adaptor_calls] {
		while (adaptor_calls.load(std::memory_order_acquire) < 3) {
			std::this_thread::yield();
		}
		return 7;
	});
	auto c = common::lazy_task<int>([] { return 9; });
	auto inner = common::when_any(a, b);
	auto outer = common::when_all(inner, c);
	auto chained = outer.then([](std::tuple<std::variant<std::monostate, std::monostate, int>, int> values) {
		int bonus = 0;
		const auto& any_value = std::get<0>(values);
		if (any_value.index() == 2) {
			bonus = std::get<2>(any_value);
		}
		return std::get<1>(values) + bonus;
	});
	aver::verify(adaptor_calls.load() == 0, "组合构造与 then 均不执行回调");
	const int value = chained.get();
	aver::verify(value == 9 || value == 16, "嵌套组合与 then 链结果正确");
	aver::verify(chained.get() == value, "嵌套组合结果缓存");
	aver::verify(adaptor_calls.load() == 3, "嵌套组合仅触发一次底层 for_each");
}

// @brief 深 then 链：堆上协程帧 + 对称转移，执行/销毁栈深度均为 O(1)。
void test_deep_then_chain() {
	constexpr int kDepth = 4096;
	common::lazy_task<int> chain([] { return 0; });
	for (int i = 0; i < kDepth; ++i) {
		chain = chain.then([](int value) { return value + 1; });
	}
	aver::verify(chain.get() == kDepth, "深 then 链对称转移无栈溢出且结果正确");
	aver::verify(chain.get() == kDepth, "深 then 链结果缓存");

	common::lazy_task<int> throwing([]() -> int { throw std::runtime_error("deep then"); });
	for (int i = 0; i < 2048; ++i) {
		throwing = throwing.then([](int value) { return value + 1; });
	}
	bool caught = false;
	try {
		throwing.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught, "深 then 链异常传播不爆栈且清理上游");
}

// @brief compute_chunk_size 边界。
void test_compute_chunk_size() {
	using common::detail::compute_chunk_size;
	aver::verify(compute_chunk_size(0, 4) == 1, "chunk: n=0 返回 1");
	aver::verify(compute_chunk_size(10, 4) == 1, "chunk: n <= workers*4 返回 1");
	aver::verify(compute_chunk_size(100, 4) == 6, "chunk: n / (workers*4)");
	aver::verify(compute_chunk_size(10, 0) == 1, "chunk: workers=0 返回 1");
}

// @brief 自定义 executor 测试替身：按成员函数约定满足 executor 概念，内联执行并记录投递次数。
struct inline_test_executor {
	std::atomic<std::size_t> submitted{ 0 };
	std::atomic<std::size_t> worker_thread_hash{ 0 };
	std::atomic<bool> stopped{ false };

	std::size_t worker_count() const noexcept { return 1; }

	bool submit_work(std::move_only_function<void()> work) noexcept {
		if (stopped.load(std::memory_order_acquire)) {
			return false;
		}
		submitted.fetch_add(1, std::memory_order_relaxed);
		worker_thread_hash.store(std::hash<std::thread::id>{}(std::this_thread::get_id()),
			std::memory_order_release);
		work();
		return true;
	}

	bool is_worker_of() const noexcept { return false; }
	bool try_run_one() noexcept { return false; }
	bool stop_requested() const noexcept { return stopped.load(std::memory_order_acquire); }
};

// @brief 测试用外部协程类型：验证任意协程可通过 operator co_await 等待 lazy_task。
template <typename T>
struct await_test_coro {
	struct promise_type {
		std::optional<T> value;
		std::exception_ptr error;

		await_test_coro get_return_object() {
			return await_test_coro{ std::coroutine_handle<promise_type>::from_promise(*this) };
		}
		std::suspend_always initial_suspend() noexcept { return {}; }
		std::suspend_always final_suspend() noexcept { return {}; }
		void return_value(T result) { value.emplace(std::move(result)); }
		void unhandled_exception() noexcept { error = std::current_exception(); }
	};
	using handle_type = std::coroutine_handle<promise_type>;
	handle_type handle{};
	explicit await_test_coro(handle_type h) noexcept : handle(h) {}
	await_test_coro(const await_test_coro&) = delete;
	await_test_coro& operator=(const await_test_coro&) = delete;
	~await_test_coro() {
		if (handle) {
			handle.destroy();
		}
	}
	void resume() {
		if (handle && !handle.done()) {
			handle.resume();
		}
	}
	[[nodiscard]] bool done() const noexcept { return handle && handle.done(); }
	T result() {
		if (handle.promise().error) {
			std::rethrow_exception(handle.promise().error);
		}
		return *handle.promise().value;
	}
};

template <>
struct await_test_coro<void> {
	struct promise_type {
		std::exception_ptr error;

		await_test_coro get_return_object() {
			return await_test_coro{ std::coroutine_handle<promise_type>::from_promise(*this) };
		}
		std::suspend_always initial_suspend() noexcept { return {}; }
		std::suspend_always final_suspend() noexcept { return {}; }
		void return_void() const noexcept {}
		void unhandled_exception() noexcept { error = std::current_exception(); }
	};
	using handle_type = std::coroutine_handle<promise_type>;
	handle_type handle{};
	explicit await_test_coro(handle_type h) noexcept : handle(h) {}
	await_test_coro(const await_test_coro&) = delete;
	await_test_coro& operator=(const await_test_coro&) = delete;
	~await_test_coro() {
		if (handle) {
			handle.destroy();
		}
	}
	void resume() {
		if (handle && !handle.done()) {
			handle.resume();
		}
	}
	[[nodiscard]] bool done() const noexcept { return handle && handle.done(); }
	void result() {
		if (handle.promise().error) {
			std::rethrow_exception(handle.promise().error);
		}
	}
};

inline await_test_coro<int> await_two_tasks(common::lazy_task<int> first,
	common::lazy_task<int> second) {
	const int a = co_await first;
	const int b = co_await second;
	co_return a + b;
}

inline await_test_coro<int> await_one_plus(common::lazy_task<int> task, int increment) {
	const int value = co_await task;
	co_return value + increment;
}

// @brief executor 抽象特征：async::thread_pool 兼容、自定义 executor 成员约定、for_each/all/any 泛化。
void test_executor_abstraction() {
	static_assert(common::executor<async::thread_pool>, "async::thread_pool 满足 executor");
	static_assert(common::executor<inline_test_executor>, "自定义 executor 满足 executor");

	inline_test_executor exec;
	std::vector<int> data{ 1, 2, 3, 4 };
	std::atomic<int> sum{ 0 };
	auto each = common::for_each(data, [&sum](int value) {
		sum.fetch_add(value, std::memory_order_relaxed);
	}) | exec;
	aver::verify(exec.submitted.load() == 0, "自定义 executor 构造不投递");
	each.get();
	aver::verify(sum.load() == 10, "for_each 在自定义 executor 上执行");
	aver::verify(exec.submitted.load() > 0, "自定义 executor 收到提交任务");

	auto all_task = common::all(data, [](int value) { return value > 0; }) | exec;
	aver::verify(all_task.get() == true, "all 在自定义 executor 上执行");
	auto any_task = common::any(data, [](int value) { return value == 3; }) | exec;
	aver::verify(any_task.get() == true, "any 在自定义 executor 上执行");
}

// @brief schedule_from / transfer：目标 executor 发布、跨池执行与异常/拒绝处理。
void test_schedule_from_and_transfer() {
	inline_test_executor inline_exec;
	std::atomic<int> runs{ 0 };
	auto base = common::lazy_task<int>([&runs] {
		runs.fetch_add(1, std::memory_order_relaxed);
		return 5;
	});
	auto delivered = common::schedule_from(base, inline_exec);
	aver::verify(inline_exec.submitted.load() == 0, "schedule_from 构造不投递");
	aver::verify(delivered.get() == 5, "schedule_from 返回上游结果");
	aver::verify(inline_exec.submitted.load() == 1, "schedule_from 投递一次发布任务");
	aver::verify(delivered.get() == 5 && inline_exec.submitted.load() == 1, "schedule_from 结果缓存");

	auto failing = common::lazy_task<int>([]() -> int {
		throw std::runtime_error("schedule_from upstream");
	});
	auto delivered_fail = common::schedule_from(failing, inline_exec);
	bool caught = false;
	try {
		delivered_fail.get();
	}
	catch (const std::runtime_error& error) {
		caught = std::string(error.what()) == "schedule_from upstream";
	}
	aver::verify(caught, "schedule_from 透传上游异常");
	aver::verify(inline_exec.submitted.load() == 2, "schedule_from 异常也经 executor 发布");

	inline_test_executor stopped_exec;
	stopped_exec.stopped.store(true, std::memory_order_release);
	auto rejected = common::schedule_from(common::lazy_task<int>([] { return 1; }), stopped_exec);
	bool rejected_ok = false;
	try {
		rejected.get();
	}
	catch (const std::runtime_error&) {
		rejected_ok = true;
	}
	aver::verify(rejected_ok, "schedule_from 遇到拒绝投递的 executor 抛异常");

	std::atomic<int> void_runs{ 0 };
	inline_test_executor void_exec;
	auto void_delivered = common::schedule_from(
		common::lazy_task<void>([&void_runs] { void_runs.fetch_add(1); }), void_exec);
	void_delivered.get();
	aver::verify(void_runs.load() == 1 && void_exec.submitted.load() == 1,
		"schedule_from 支持 void 任务");

	auto schedule_source = std::make_shared<std::stop_source>();
	auto schedule_upstream = common::detail::make_stop_task<int>([] { return 3; }, schedule_source);
	auto schedule_late = common::schedule_from(schedule_upstream, inline_exec);
	schedule_source->request_stop();
	aver::verify(schedule_late.get_stop_token().stop_requested(),
		"schedule_from 构造后上游 request_stop 仍传播到下游 token");

	async::thread_pool pool(2);
	const std::size_t main_hash = std::hash<std::thread::id>{}(std::this_thread::get_id());
	std::atomic<std::size_t> worker_hash{ 0 };
	std::atomic<int> transfer_runs{ 0 };
	auto producer = common::lazy_task<int>([&] {
		transfer_runs.fetch_add(1, std::memory_order_relaxed);
		worker_hash.store(std::hash<std::thread::id>{}(std::this_thread::get_id()),
			std::memory_order_release);
		return 9;
	});
	auto moved = common::transfer(producer, pool);
	aver::verify(transfer_runs.load() == 0, "transfer 构造不执行上游");
	aver::verify(moved.get() == 9, "transfer 返回上游结果");
	aver::verify(transfer_runs.load() == 1, "transfer 上游只执行一次");
	aver::verify(moved.get() == 9 && transfer_runs.load() == 1, "transfer 结果缓存");
	aver::verify(worker_hash.load() != main_hash, "transfer 上游在线程池 worker 上执行");

	auto transfer_fail = common::transfer(common::lazy_task<int>([]() -> int {
		throw std::runtime_error("transfer upstream");
	}), pool);
	bool transfer_caught = false;
	try {
		transfer_fail.get();
	}
	catch (const std::runtime_error& error) {
		transfer_caught = std::string(error.what()) == "transfer upstream";
	}
	aver::verify(transfer_caught, "transfer 透传上游异常");

	auto transfer_rejected = common::transfer(common::lazy_task<int>([] { return 1; }), stopped_exec);
	bool transfer_rejected_ok = false;
	try {
		transfer_rejected.get();
	}
	catch (const std::runtime_error&) {
		transfer_rejected_ok = true;
	}
	aver::verify(transfer_rejected_ok, "transfer 遇到拒绝投递的 executor 抛异常");

	std::atomic<int> moved_void_runs{ 0 };
	auto moved_void = common::transfer(
		common::lazy_task<void>([&moved_void_runs] { moved_void_runs.fetch_add(1); }), pool);
	moved_void.get();
	aver::verify(moved_void_runs.load() == 1, "transfer 支持 void 任务");

	auto transfer_source = std::make_shared<std::stop_source>();
	auto transfer_upstream = common::detail::make_stop_task<int>([] { return 3; }, transfer_source);
	auto transfer_late = common::transfer(transfer_upstream, pool);
	transfer_source->request_stop();
	aver::verify(transfer_late.get_stop_token().stop_requested(),
		"transfer 构造后上游 request_stop 仍传播到下游 token");

	// 单 worker 池内嵌套 transfer：等待时协助执行队列任务，不发生死锁。
	async::thread_pool single(1);
	std::atomic<int> nested_value{ 0 };
	const bool nested_ok = run_with_timeout_ms(std::chrono::milliseconds(5000),
		[&single, &nested_value] {
			auto future = single.enqueue([&single, &nested_value] {
				auto inner = common::lazy_task<int>([] { return 11; });
				nested_value = common::transfer(inner, single).get();
			});
			future.get();
		});
	aver::verify(nested_ok, "单 worker 池内嵌套 transfer 无死锁");
	aver::verify(nested_value.load() == 11, "单 worker 池内嵌套 transfer 结果正确");

	// 单 worker 池的 worker 在 get() 内等待另一个池完成的任务：跨池续体必须能唤醒等待者。
	async::thread_pool single_waiter(1);
	async::thread_pool other_executor(2);
	std::atomic<bool> release_other{ false };
	std::atomic<int> cross_value{ 0 };
	std::binary_semaphore started_other{ 0 };
	std::binary_semaphore entered_wait{ 0 };
	auto cross_task = common::lazy_task<int>([&] {
		started_other.release();
		release_other.wait(false, std::memory_order_acquire);
		return 21;
	});
	aver::verify(common::start_on(cross_task, other_executor), "跨池唤醒测试任务启动成功");
	started_other.acquire();
	const bool cross_ok = run_with_timeout_ms(std::chrono::milliseconds(5000), [&] {
		auto waiter = single_waiter.enqueue([&] {
			entered_wait.release();
			cross_value.store(cross_task.get(), std::memory_order_release);
		});
		entered_wait.acquire();
		release_other.store(true, std::memory_order_release);
		release_other.notify_all();
		waiter.get();
	});
	aver::verify(cross_ok && cross_value.load(std::memory_order_acquire) == 21,
		"单 worker 池跨池回调唤醒等待者无死锁");
	other_executor.wait_for_idle();
	pool.wait_for_idle();
}

// @brief let_value / let_error / let_stopped：动态接续、异常恢复、停止恢复与 stop 传播。
void test_let_adaptors() {
	std::atomic<int> base_runs{ 0 };
	std::atomic<int> inner_runs{ 0 };
	auto base = common::lazy_task<int>([&base_runs] {
		base_runs.fetch_add(1);
		return 10;
	});
	auto chained = common::let_value(base, [&inner_runs](int value) {
		return common::lazy_task<int>([value, &inner_runs] {
			inner_runs.fetch_add(1);
			return value * 2;
		});
	});
	aver::verify(base_runs.load() == 0 && inner_runs.load() == 0, "let_value 构造不求值");
	aver::verify(chained.get() == 20, "let_value 结果正确");
	aver::verify(chained.get() == 20 && base_runs.load() == 1 && inner_runs.load() == 1,
		"let_value 结果缓存且只运行一次");

	std::atomic<int> void_runs{ 0 };
	auto void_upstream = common::lazy_task<void>([&void_runs] { void_runs.fetch_add(1); });
	auto void_chained = common::let_value(void_upstream, [&void_runs] {
		return common::lazy_task<int>([&void_runs] {
			void_runs.fetch_add(1);
			return 7;
		});
	});
	aver::verify(void_runs.load() == 0, "let_value void 上游构造不求值");
	aver::verify(void_chained.get() == 7 && void_runs.load() == 2, "let_value 支持 void 上游");

	bool fn_called = false;
	auto ok = common::let_error(common::lazy_task<int>([] { return 4; }),
		[&fn_called](std::exception_ptr) {
			fn_called = true;
			return common::lazy_task<int>([] { return 99; });
		});
	aver::verify(ok.get() == 4 && !fn_called, "let_error 成功路径不调用 fn");

	auto recovered = common::let_error(
		common::lazy_task<int>([]() -> int { throw std::runtime_error("boom"); }),
		[](std::exception_ptr error) {
			bool matched = false;
			try {
				if (error) {
					std::rethrow_exception(error);
				}
			}
			catch (const std::runtime_error& e) {
				matched = std::string(e.what()) == "boom";
			}
			return common::lazy_task<int>([matched] { return matched ? 99 : -1; });
		});
	aver::verify(recovered.get() == 99, "let_error 捕获上游异常并恢复");

	std::atomic<bool> void_recovered{ false };
	auto void_error = common::let_error(
		common::lazy_task<void>([] { throw std::runtime_error("void boom"); }),
		[&void_recovered](std::exception_ptr) {
			return common::lazy_task<void>([&void_recovered] { void_recovered.store(true); });
		});
	void_error.get();
	aver::verify(void_recovered.load(), "let_error 支持 void 恢复");

	auto source = std::make_shared<std::stop_source>();
	source->request_stop();
	auto stopped_upstream = common::detail::make_stop_task<int>([] { return 3; }, source);
	auto stopped_recovered = common::let_stopped(stopped_upstream, [] {
		return common::lazy_task<int>([] { return 42; });
	});
	aver::verify(stopped_recovered.get() == 42, "let_stopped 在 stop 请求后运行恢复任务");

	bool stopped_fn_called = false;
	auto not_stopped = common::let_stopped(common::lazy_task<int>([] { return 8; }),
		[&stopped_fn_called] {
			stopped_fn_called = true;
			return common::lazy_task<int>([] { return 0; });
		});
	aver::verify(not_stopped.get() == 8 && !stopped_fn_called,
		"let_stopped 未停止时透传结果");

	auto upstream_source = std::make_shared<std::stop_source>();
	auto upstream_stop_task = common::detail::make_stop_task<int>([] { return 6; }, upstream_source);
	auto inner_source = std::make_shared<std::stop_source>();
	auto with_stop = common::let_value(upstream_stop_task, [inner_source](int value) {
		return common::detail::make_stop_task<int>([value] { return value + 1; }, inner_source);
	});
	aver::verify(with_stop.request_stop(), "let_value 外层 request_stop 生效");
	aver::verify(with_stop.get() == 7, "let_value stop 传播后仍完成任务");
	aver::verify(upstream_source->stop_requested(), "let_value 停止上游");
	aver::verify(inner_source->stop_requested(), "let_value 停止动态生成的下游");

	auto late_source = std::make_shared<std::stop_source>();
	auto late_upstream = common::detail::make_stop_task<int>([] { return 2; }, late_source);
	auto late_value = common::let_value(late_upstream, [](int value) {
		return common::lazy_task<int>([value] { return value + 1; });
	});
	late_source->request_stop();
	aver::verify(late_value.get_stop_token().stop_requested(),
		"let_value 构造后上游 request_stop 仍传播到下游 token");
}

// @brief split / bulk：多播一次求值、并行 bulk 调用、异常与 void。
void test_split_and_bulk() {
	std::atomic<int> runs{ 0 };
	auto base = common::lazy_task<int>([&runs] {
		runs.fetch_add(1);
		return 42;
	});
	auto shared = common::split(base);
	auto plus_one = shared.then([](int value) { return value + 1; });
	auto times_two = shared.then([](int value) { return value * 2; });
	int r1 = 0;
	int r2 = 0;
	std::thread t1([&plus_one, &r1] { r1 = plus_one.get(); });
	std::thread t2([&times_two, &r2] { r2 = times_two.get(); });
	t1.join();
	t2.join();
	aver::verify(r1 == 43 && r2 == 84, "split 多播派生结果正确");
	aver::verify(runs.load() == 1, "split 并发求值只执行一次");
	aver::verify(shared.get() == 42, "split 共享缓存结果");

	async::thread_pool pool(4);
	std::atomic<int> upstream_runs{ 0 };
	std::atomic<std::uint64_t> bulk_calls{ 0 };
	std::atomic<std::uint64_t> sum{ 0 };
	auto upstream = common::lazy_task<int>([&upstream_runs] {
		upstream_runs.fetch_add(1);
		return 10;
	});
	auto bulked = common::bulk(upstream, 200,
		[&bulk_calls, &sum](std::size_t index, int& value) {
			bulk_calls.fetch_add(1, std::memory_order_relaxed);
			sum.fetch_add(index + static_cast<std::uint64_t>(value), std::memory_order_relaxed);
		}, pool);
	aver::verify(upstream_runs.load() == 0 && bulk_calls.load() == 0, "bulk 构造不求值");
	aver::verify(bulked.get() == 10, "bulk 返回上游值");
	aver::verify(upstream_runs.load() == 1, "bulk 上游只执行一次");
	aver::verify(bulk_calls.load() == 200, "bulk 调用次数与 count 一致");
	const std::uint64_t expected = 199ULL * 200ULL / 2ULL + 200ULL * 10ULL;
	aver::verify(sum.load() == expected, "bulk 所有 index/value 正确");
	aver::verify(bulked.get() == 10 && bulk_calls.load() == 200, "bulk 结果缓存不重复执行");

	std::atomic<std::uint64_t> void_calls{ 0 };
	auto void_bulk = common::bulk(common::lazy_task<void>([] {}), 64,
		[&void_calls](std::size_t index) {
			void_calls.fetch_add(index + 1, std::memory_order_relaxed);
		}, pool);
	void_bulk.get();
	aver::verify(void_calls.load() == 64ULL * 65ULL / 2ULL, "bulk 支持 void 任务");

	bool bulk_threw = false;
	auto bad_bulk = common::bulk(common::lazy_task<int>([] { return 1; }), 100,
		[](std::size_t index, int&) {
			if (index == 5) {
				throw std::runtime_error("bulk boom");
			}
		}, pool);
	try {
		bad_bulk.get();
	}
	catch (const std::runtime_error& error) {
		bulk_threw = std::string(error.what()) == "bulk boom";
	}
	aver::verify(bulk_threw, "bulk 回调异常传播到 get()");

	std::atomic<int> default_bulk_calls{ 0 };
	auto default_bulk = common::bulk(common::lazy_task<int>([] { return 3; }), 32,
		[&default_bulk_calls](std::size_t, int&) {
			default_bulk_calls.fetch_add(1, std::memory_order_relaxed);
		});
	aver::verify(default_bulk.get() == 3 && default_bulk_calls.load() == 32,
		"bulk 未指定 executor 时使用默认线程池");
	pool.wait_for_idle();
}

// @brief lazy_task 异步等待：外部协程 co_await 空闲任务（对称转移）与运行中任务（异步挂起恢复）。
void test_co_await_async() {
	const auto main_hash = std::hash<std::thread::id>{}(std::this_thread::get_id());
	std::atomic<int> once_runs{ 0 };
	std::atomic<std::size_t> inline_thread_hash{ 0 };
	common::lazy_task<int> first([&] {
		once_runs.fetch_add(1);
		inline_thread_hash.store(std::hash<std::thread::id>{}(std::this_thread::get_id()),
			std::memory_order_release);
		return 3;
	});
	common::lazy_task<int> second([] { return 4; });
	auto sync_coro = await_two_tasks(first, second);
	aver::verify(!sync_coro.done(), "测试协程初始未执行");
	sync_coro.resume();
	aver::verify(sync_coro.done(), "co_await 空闲任务内联驱动至完成");
	aver::verify(sync_coro.result() == 7, "co_await 结果正确");
	aver::verify(once_runs.load() == 1 && inline_thread_hash.load() == main_hash,
		"co_await 空闲任务在当前线程对称转移执行且只执行一次");

	async::thread_pool pool(2);
	std::binary_semaphore gate{ 0 };
	std::atomic<bool> started{ false };
	auto slow = common::lazy_task<int>([&gate, &started] {
		started.store(true, std::memory_order_release);
		started.notify_all();
		gate.acquire();
		return 30;
	});
	aver::verify(common::start_on(slow, pool), "start_on 投递成功");
	while (!started.load(std::memory_order_acquire)) {
		started.wait(false, std::memory_order_acquire);
	}
	auto async_coro = await_one_plus(slow, 1);
	async_coro.resume();
	aver::verify(!async_coro.done(), "co_await 运行中任务挂起父协程");
	gate.release();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!async_coro.done() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::yield();
	}
	aver::verify(async_coro.done(), "任务完成后异步恢复父协程");
	aver::verify(async_coro.result() == 31, "异步 co_await 结果正确");
	aver::verify(slow.get() == 30 && slow.ready(), "start_on 启动的任务可重复 get 缓存");

	auto failing = common::lazy_task<int>([]() -> int {
		throw std::runtime_error("await boom");
	});
	auto fail_coro = await_one_plus(failing, 1);
	fail_coro.resume();
	aver::verify(fail_coro.done(), "co_await 异常任务后父协程完成");
	bool caught = false;
	try {
		fail_coro.result();
	}
	catch (const std::runtime_error& error) {
		caught = std::string(error.what()) == "await boom";
	}
	aver::verify(caught, "co_await 异常传播到父协程");
	pool.wait_for_idle();
}

// @brief 跨 pool then 链：then 的 Fn 始终在 get() 调用线程按链式顺序执行。
void test_cross_pool_then_order() {
	async::thread_pool pool_a(2);
	async::thread_pool pool_b(2);
	const std::thread::id main_id = std::this_thread::get_id();
	std::vector<int> values;
	std::vector<std::thread::id> callback_threads;
	std::atomic<std::size_t> producer_hash{ 0 };

	auto base = common::lazy_task<int>([&producer_hash] {
		producer_hash.store(std::hash<std::thread::id>{}(std::this_thread::get_id()),
			std::memory_order_release);
		return 1;
	});
	auto first_hop = common::transfer(base, pool_a);
	auto first_then = first_hop.then([&](int value) {
		values.push_back(value);
		callback_threads.push_back(std::this_thread::get_id());
		return value + 1;
	});
	auto second_hop = common::schedule_from(first_then, pool_b);
	auto final_then = second_hop.then([&](int value) {
		values.push_back(value);
		callback_threads.push_back(std::this_thread::get_id());
		return value * 10 + 5;
	});

	aver::verify(values.empty(), "跨 pool then 链构造不执行回调");
	aver::verify(final_then.get() == 25, "跨 pool then 链结果正确");
	aver::verify(values.size() == 2 && values[0] == 1 && values[1] == 2,
		"跨 pool then 链顺序保持");
	bool all_on_caller = callback_threads.size() == 2;
	for (const auto& id : callback_threads) {
		all_on_caller = all_on_caller && id == main_id;
	}
	aver::verify(all_on_caller, "then 的 Fn 在 get() 调用线程执行");
	aver::verify(producer_hash.load() != std::hash<std::thread::id>{}(main_id),
		"跨 pool 上游生产者在线程池 worker 上执行");
	aver::verify(final_then.get() == 25, "跨 pool then 链结果缓存");

	// 两个不同 pool 上的并行任务汇合后，then 仍在 get() 调用线程按顺序执行。
	std::vector<int> data_a{ 1, 2, 3 };
	std::vector<int> data_b{ 4, 5, 6 };
	std::atomic<int> sum_a{ 0 };
	std::atomic<int> sum_b{ 0 };
	auto task_a = common::for_each(data_a, [&sum_a](int value) {
		sum_a.fetch_add(value, std::memory_order_relaxed);
	}) | pool_a;
	auto task_b = common::for_each(data_b, [&sum_b](int value) {
		sum_b.fetch_add(value, std::memory_order_relaxed);
	}) | pool_b;
	std::vector<std::thread::id> joined_threads;
	auto joined = common::when_all(task_a, task_b).then([&joined_threads] {
		joined_threads.push_back(std::this_thread::get_id());
	});
	joined.get();
	aver::verify(sum_a.load() == 6 && sum_b.load() == 15, "跨 pool when_all 结果正确");
	aver::verify(joined_threads.size() == 1 && joined_threads[0] == main_id,
		"跨 pool when_all 后的 then 在 get() 调用线程执行");
	pool_a.wait_for_idle();
	pool_b.wait_for_idle();
}

// @brief fan-out 多等待者：运行中任务的多个 co_await 异步挂起不阻塞线程；then 下游 stop 隔离。
void test_fanout_waiters_and_stop_isolation() {
	async::thread_pool pool(2);
	std::binary_semaphore gate{ 0 };
	std::atomic<bool> started{ false };
	auto shared = common::lazy_task<int>([&gate, &started] {
		started.store(true, std::memory_order_release);
		started.notify_all();
		gate.acquire();
		return 50;
	});
	aver::verify(common::start_on(shared, pool), "fan-out start_on 投递成功");
	while (!started.load(std::memory_order_acquire)) {
		started.wait(false, std::memory_order_acquire);
	}

	auto waiter_one = await_one_plus(shared, 1);
	auto waiter_two = await_one_plus(shared, 2);
	std::atomic<int> resumed{ 0 };
	std::thread thread_one([&waiter_one, &resumed] {
		waiter_one.resume();
		resumed.fetch_add(1, std::memory_order_release);
	});
	std::thread thread_two([&waiter_two, &resumed] {
		waiter_two.resume();
		resumed.fetch_add(1, std::memory_order_release);
	});
	const auto suspend_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	while (resumed.load(std::memory_order_acquire) < 2
		&& std::chrono::steady_clock::now() < suspend_deadline) {
		std::this_thread::yield();
	}
	aver::verify(resumed.load(std::memory_order_acquire) == 2 && !shared.ready(),
		"多个 co_await 对运行中任务均挂起而非阻塞线程");
	gate.release();
	const auto done_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while ((!waiter_one.done() || !waiter_two.done())
		&& std::chrono::steady_clock::now() < done_deadline) {
		std::this_thread::yield();
	}
	thread_one.join();
	thread_two.join();
	aver::verify(waiter_one.done() && waiter_two.done(), "任务完成后所有等待者被恢复");
	aver::verify(waiter_one.result() == 51 && waiter_two.result() == 52,
		"fan-out 多等待者结果正确");

	auto source = std::make_shared<std::stop_source>();
	auto upstream = common::detail::make_stop_task<int>([] { return 5; }, source);
	auto branch_a = upstream.then([](int value) { return value + 1; });
	auto branch_b = upstream.then([](int value) { return value + 2; });
	aver::verify(branch_a.request_stop(), "then 下游 A request_stop 返回 true");
	aver::verify(source->stop_requested(), "then 下游 A 停止转发到上游叶子");
	aver::verify(branch_a.get_stop_token().stop_requested(), "then 下游 A 自身 token 已触发");
	aver::verify(!branch_b.get_stop_token().stop_requested(),
		"then 兄弟下游 B 的 token 不受 A 停止影响");
	aver::verify(branch_b.get() == 7, "兄弟下游 B 仍可完成求值");
	pool.wait_for_idle();
}

// @brief 深层嵌套 when_all / when_any：协程协调器挂起等待，调用栈深度保持 O(1)。
void test_deep_nested_combinators() {
	aver::verify(common::detail::default_combinator_pool().snapshot().thread_count >= 2,
		"默认组合子线程池至少 2 个 worker");
	constexpr int kAllDepth = 1024;
	common::lazy_task<int> all_chain([] { return 0; });
	for (int i = 0; i < kAllDepth; ++i) {
		all_chain = common::when_all(all_chain).then([](std::tuple<int> values) {
			return std::get<0>(values) + 1;
		});
	}
	const int all_value = all_chain.get();
	aver::verify(all_value == kAllDepth, "深嵌套 when_all 结果正确且不爆栈");

	constexpr int kAnyDepth = 1024;
	common::lazy_task<int> any_chain([] { return 0; });
	for (int i = 0; i < kAnyDepth; ++i) {
		any_chain = common::when_any(any_chain).then([](std::variant<std::monostate, int> value) {
			return std::get<1>(value) + 1;
		});
	}
	const int any_value = any_chain.get();
	aver::verify(any_value == kAnyDepth, "深嵌套 when_any 结果正确且不爆栈");
	common::detail::default_combinator_pool().wait_for_idle();
}

struct p2300_coro_frame {
	struct promise_type : exec::with_awaitable_senders<promise_type> {
		int value{ 0 };
		p2300_coro_frame get_return_object() { return { std::coroutine_handle<promise_type>::from_promise(*this) }; }
		std::suspend_always initial_suspend() noexcept { return {}; }
		std::suspend_always final_suspend() noexcept { return {}; }
		void return_value(int v) noexcept { value = v; }
		void unhandled_exception() noexcept { std::terminate(); }
	};
	std::coroutine_handle<promise_type> h;
	~p2300_coro_frame() { if (h) h.destroy(); }
};

inline p2300_coro_frame coro_await_inline_and_when_all() {
	const int a = co_await (exec::just(20) | exec::then([](int x) { return x + 1; }));
	const auto [b, c] = co_await exec::when_all(exec::just(10), exec::just(11));
	co_return a + b + c;
}

inline p2300_coro_frame coro_await_async_pool(exec::thread_pool_scheduler sch, std::atomic<bool>& done) {
	const int a = co_await (exec::schedule(sch) | exec::then([] { return 19; }));
	const int b = co_await (exec::just(23) | exec::continues_on(sch));
	done.store(true, std::memory_order_release);
	done.notify_all();
	co_return a + b;
}

// @brief P2300 停止令牌、回调自销毁、跨线程注销与环境属性查询。
void test_p2300_stop_tokens_and_env() {
	static_assert(exec::unstoppable_token<exec::never_stop_token>);
	static_assert(exec::stoppable_token<exec::inplace_stop_token>);
	static_assert(exec::forwarding_query(exec::get_stop_token));
	static_assert(exec::forwarding_query(exec::get_allocator));
	static_assert(exec::forwarding_query(exec::get_domain));

	exec::never_stop_token never_tok;
	aver::verify(!never_tok.stop_possible() && !never_tok.stop_requested(), "never_stop_token 不可停止");

	exec::inplace_stop_source src;
	auto tok = src.get_token();
	aver::verify(tok.stop_possible() && !tok.stop_requested(), "初始 inplace_stop_token 未停止");

	// 注销未触发的回调不执行。
	int cancelled_hits = 0;
	{ exec::inplace_stop_callback cb(tok, [&cancelled_hits] { ++cancelled_hits; }); }
	int h1 = 0, h2 = 0;
	exec::inplace_stop_callback cb1(tok, [&h1] { ++h1; });
	exec::inplace_stop_callback cb2(tok, [&h2] { ++h2; });
	aver::verify(src.request_stop() && !src.request_stop(), "request_stop 幂等");
	aver::verify(cancelled_hits == 0 && h1 == 1 && h2 == 1 && tok.stop_requested(), "多回调触发且已注销不触发");

	// 回调内自销毁不死锁。
	exec::inplace_stop_source s2;
	using cb_t = exec::inplace_stop_callback<std::move_only_function<void()>>;
	std::optional<cb_t> self_cb;
	self_cb.emplace(s2.get_token(), [&] { self_cb.reset(); });
	s2.request_stop();
	aver::verify(!self_cb.has_value(), "回调内自销毁不死锁");

	// 已停止令牌上注册回调立即执行。
	int late_hits = 0;
	exec::inplace_stop_callback late(s2.get_token(), [&late_hits] { ++late_hits; });
	aver::verify(late_hits == 1, "已停止令牌注册回调立即执行");

	// 跨线程注册与注销竞争。
	exec::inplace_stop_source s3;
	std::atomic<int> race_hits{ 0 };
	std::thread requester([&] {
		std::this_thread::yield();
		s3.request_stop();
	});
	{
		exec::inplace_stop_callback rcb(s3.get_token(), [&race_hits] { race_hits.fetch_add(1, std::memory_order_relaxed); });
	}
	requester.join();
	aver::verify(race_hits.load(std::memory_order_relaxed) <= 1, "跨线程注销与触发至多执行一次");

	// env / prop 单属性与多属性查询。
	auto e = exec::env{ exec::prop{ exec::get_stop_token, tok } };
	static_assert(std::same_as<decltype(exec::get_stop_token(e)), exec::inplace_stop_token>);
	aver::verify(exec::get_stop_token(e).stop_requested(), "单属性 env 查询");

	auto e2 = exec::env{ exec::prop{ exec::get_domain, exec::default_domain{} }, exec::prop{ exec::get_stop_token, tok } };
	aver::verify(exec::get_stop_token(e2).stop_requested(), "多属性 env 查询");

	exec::inline_scheduler isch;
	aver::verify(exec::get_forward_progress_guarantee(isch) == exec::forward_progress_guarantee::concurrent,
		"inline_scheduler 前进保证");
}

// @brief P2300 工厂、转换算子、错误处理与停止语义。
void test_p2300_factories_and_transforms() {
	static_assert(exec::sender<decltype(exec::just(1))>);
	static_assert(exec::sender<decltype(exec::just_error(1))>);
	static_assert(exec::sender<decltype(exec::just_stopped())>);
	static_assert(exec::sends_stopped<decltype(exec::just_stopped()), exec::empty_env>);

	auto v0 = exec::sync_wait(exec::just());
	aver::verify(v0.has_value(), "just() 空值完成");

	auto vm = exec::sync_wait(exec::just(1, 2.5, std::string("ok")));
	aver::verify(vm && std::get<0>(*vm) == 1 && std::get<1>(*vm) == 2.5 && std::get<2>(*vm) == "ok", "just 多值完成");

	auto v_then = exec::sync_wait(exec::just(10) | exec::then([](int x) { return x * 3 + 1; }));
	aver::verify(v_then && std::get<0>(*v_then) == 31, "just | then");

	// void then。
	int side = 0;
	auto v_void = exec::sync_wait(exec::just(5) | exec::then([&side](int x) { side = x * 2; }));
	aver::verify(v_void.has_value() && side == 10, "then 返回 void");

	// then 抛出异常传播到 upon_error 与 sync_wait。
	bool caught = false;
	try {
		[[maybe_unused]] auto r = exec::sync_wait(exec::just(1) | exec::then([](int) -> int { throw std::runtime_error("boom"); }));
	} catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught, "then 异常传播至 sync_wait");

	auto v_ue = exec::sync_wait(exec::just_error(std::runtime_error("e")) | exec::upon_error([](const std::runtime_error&) { return 7; }));
	aver::verify(v_ue && std::get<0>(*v_ue) == 7, "upon_error 按具体异常类型恢复");

	auto v_ue_pass = exec::sync_wait(exec::just(55) | exec::upon_error([](auto&&) { return -1; }));
	aver::verify(v_ue_pass && std::get<0>(*v_ue_pass) == 55, "upon_error 值通道透传");

	auto v_us = exec::sync_wait(exec::just_stopped() | exec::upon_stopped([] { return 9; }));
	aver::verify(v_us && std::get<0>(*v_us) == 9, "upon_stopped 恢复");

	auto v_us_pass = exec::sync_wait(exec::just(66) | exec::upon_stopped([] { return -1; }));
	aver::verify(v_us_pass && std::get<0>(*v_us_pass) == 66, "upon_stopped 值通道透传");

	auto v_opt_s = exec::sync_wait(exec::just_stopped() | exec::stopped_as_optional());
	aver::verify(v_opt_s && !std::get<0>(*v_opt_s).has_value(), "stopped_as_optional 停止转空 optional");

	auto v_opt_v = exec::sync_wait(exec::just(12) | exec::stopped_as_optional());
	aver::verify(v_opt_v && std::get<0>(*v_opt_v) == 12, "stopped_as_optional 值保留");

	bool stopped_err = false;
	try {
		[[maybe_unused]] auto r = exec::sync_wait(exec::just_stopped() | exec::stopped_as_error(std::runtime_error("stopped")));
	} catch (const std::runtime_error&) {
		stopped_err = true;
	}
	aver::verify(stopped_err, "stopped_as_error 将停止转为错误");

	auto v_var = exec::sync_wait(exec::just(42) | exec::into_variant());
	aver::verify(v_var.has_value(), "into_variant 包装成功");
}

// @brief P2300 let_*、bulk、无锁 run_loop 与 thread_pool_scheduler。
void test_p2300_let_bulk_and_schedulers() {
	static_assert(exec::scheduler<exec::inline_scheduler>);
	static_assert(exec::scheduler<exec::run_loop::scheduler_type>);
	static_assert(exec::scheduler<exec::thread_pool_scheduler>);

	aver::verify(std::get<0>(*exec::sync_wait(exec::just(5) | exec::let_value([](int x) { return exec::just(x + 3); }))) == 8, "let_value");
	aver::verify(std::get<0>(*exec::sync_wait(exec::just_error(42) | exec::let_error([](int er) { return exec::just(er + 1); }))) == 43, "let_error");
	aver::verify(std::get<0>(*exec::sync_wait(exec::just_stopped() | exec::let_stopped([] { return exec::just(99); }))) == 99, "let_stopped");

	int bsum = 0;
	auto v_bulk = exec::sync_wait(
		exec::just(10)
		| exec::then([](int x) { return x * 2; })
		| exec::bulk(4, [&bsum](int i, int& v) { bsum += i + v; })
		| exec::then([](int x) { return x + 1; }));
	aver::verify(v_bulk && std::get<0>(*v_bulk) == 21 && bsum == 86, "bulk 索引与值累加");

	// 无锁 run_loop 多生产者投递与 FIFO 排空。
	exec::run_loop loop;
	std::thread runner([&loop] { loop.run(); });
	auto v_rl = exec::sync_wait(exec::starts_on(loop.get_scheduler(), exec::just(12) | exec::then([](int x) { return x * 3; })));
	auto v_co = exec::sync_wait(exec::just(6) | exec::continues_on(loop.get_scheduler()) | exec::then([](int x) { return x + 1; }));
	loop.finish();
	runner.join();
	aver::verify(v_rl && std::get<0>(*v_rl) == 36 && v_co && std::get<0>(*v_co) == 7, "run_loop starts_on/continues_on");

	// thread_pool_scheduler 跨线程调度。
	async::thread_pool pool(2);
	auto psch = exec::get_scheduler_for(pool);
	auto main_id = std::this_thread::get_id();
	auto v_tp = exec::sync_wait(exec::schedule(psch) | exec::then([&] { return std::this_thread::get_id() != main_id ? 42 : 0; }));
	aver::verify(v_tp && std::get<0>(*v_tp) == 42, "thread_pool_scheduler 在 worker 执行");

	auto v_on = exec::sync_wait(exec::starts_on(psch, exec::just(7) | exec::then([](int x) { return x * 6; })));
	aver::verify(v_on && std::get<0>(*v_on) == 42, "thread_pool_scheduler starts_on");

	auto v_sf = exec::sync_wait(exec::schedule_from(psch, exec::just(10)) | exec::then([](int x) { return x + 5; }));
	aver::verify(v_sf && std::get<0>(*v_sf) == 15, "thread_pool_scheduler schedule_from");
}

// @brief P2300 split、when_all、sync_wait、协程互通与 lazy_task 双向桥接。
void test_p2300_split_when_all_and_coro_bridge() {
	// split 单次执行与错误/停止传播。
	int sruns = 0;
	auto shared = exec::just(21) | exec::then([&sruns](int x) { ++sruns; return x * 2; }) | exec::split();
	aver::verify(std::get<0>(*exec::sync_wait(shared)) == 42 && std::get<0>(*exec::sync_wait(shared)) == 42 && sruns == 1, "split 仅执行一次");

	auto shared_stop = exec::just_stopped() | exec::split();
	aver::verify(!exec::sync_wait(shared_stop).has_value(), "split 传播停止");

	// when_all 多类型汇聚与 when_all_with_variant。
	auto wall = exec::sync_wait(exec::when_all(exec::just(1), exec::just(2.5), exec::just(3)));
	aver::verify(wall && std::get<0>(*wall) == 1 && std::get<1>(*wall) == 2.5 && std::get<2>(*wall) == 3, "when_all 多类型结果");

	auto wallv = exec::sync_wait_with_variant(exec::just(77));
	aver::verify(wallv.has_value(), "sync_wait_with_variant 成功");

	auto wall_stop = exec::sync_wait(exec::when_all(exec::just(1), exec::just_stopped()));
	aver::verify(!wall_stop.has_value(), "when_all 停止传播");

	// 同步与异步 with_awaitable_senders 协程互通。
	auto c_sync = coro_await_inline_and_when_all();
	c_sync.h.resume();
	aver::verify(c_sync.h.done() && c_sync.h.promise().value == 42, "with_awaitable_senders 同步恢复无二次恢复崩溃");

	async::thread_pool pool(2);
	std::atomic<bool> async_done{ false };
	auto c_async = coro_await_async_pool(exec::get_scheduler_for(pool), async_done);
	c_async.h.resume();
	while (!async_done.load(std::memory_order_acquire)) {
		async_done.wait(false, std::memory_order_acquire);
	}
	aver::verify(c_async.h.done() && c_async.h.promise().value == 42, "with_awaitable_senders 异步线程池恢复");

	// lazy_task <-> exec::sender 双向桥接与补齐算子。
	auto bridged_out = exec::sync_wait(common::as_sender(common::lazy_task<int>([] { return 100; })) | exec::then([](int x) { return x + 23; }));
	aver::verify(bridged_out && std::get<0>(*bridged_out) == 123, "as_sender 桥接");
	auto bridged_in = common::from_sender(exec::just(7) | exec::then([](int x) { return x * 6; }));
	aver::verify(bridged_in.get() == 42, "from_sender 桥接");

	auto ue = common::upon_error(common::lazy_task<int>([]() -> int { throw std::runtime_error("x"); }), [](std::exception_ptr) { return 77; });
	aver::verify(ue.get() == 77, "common::upon_error");
	auto src = std::make_shared<std::stop_source>();
	src->request_stop();
	auto us = common::upon_stopped(common::detail::make_stop_task<int>([] { return 1; }, src), [] { return 88; });
	aver::verify(us.get() == 88, "common::upon_stopped");
}

export void run() {
	test_lazy_task_core();
	test_lazy_task_then_and_exceptions();
	test_adaptors_basic();
	test_adaptors_input_only();
	test_short_circuit_and_stop_token();
	test_exactly_once_and_shared_get();
	test_when_all();
	test_when_any();
	test_exception_safety();
	test_worker_assist_and_deadlock();
	test_composition_nested();
	test_deep_then_chain();
	test_compute_chunk_size();
	test_executor_abstraction();
	test_schedule_from_and_transfer();
	test_let_adaptors();
	test_split_and_bulk();
	test_co_await_async();
	test_cross_pool_then_order();
	test_fanout_waiters_and_stop_isolation();
	test_deep_nested_combinators();
	test_p2300_stop_tokens_and_env();
	test_p2300_factories_and_transforms();
	test_p2300_let_bulk_and_schedulers();
	test_p2300_split_when_all_and_coro_bridge();
}
} // namespace lazy
} // namespace Test
