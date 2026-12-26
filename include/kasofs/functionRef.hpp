/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
/*******************************************************************************
 * KasoFS: Non-owning callable reference
 *	@file		functionRef.hpp
 ******************************************************************************/
#pragma once
#ifndef KASOFS_FUNCTIONREF_HPP
#define KASOFS_FUNCTIONREF_HPP

#include <solace/utils.hpp>  // fwd

#include <concepts>
#include <memory>  // std::addressof
#include <type_traits>


namespace kasofs {

/**
 * Lightweight, non-owning reference to any callable matching Signature.
 * Unlike std::function, it never allocates and is trivially copyable.
 * The referenced callable must outlive the FunctionRef.
 */
template <typename Signature>
struct FunctionRef;

template <typename R, typename... Args>
struct FunctionRef<R(Args...)> {
	constexpr FunctionRef() noexcept = default;

	constexpr FunctionRef(R (*fn)(Args...)) noexcept
		: _storage{.function = fn}
		, _invoke{fn ? +[](Storage s, Args... args) -> R {
			if constexpr (std::is_void_v<R>) {
				s.function(Solace::fwd<Args>(args)...);
			} else {
				return s.function(Solace::fwd<Args>(args)...);
			}
		} : nullptr}
	{}

	template <typename F>
		requires(!std::same_as<std::remove_cvref_t<F>, FunctionRef>
			&& !std::same_as<std::remove_cvref_t<F>, R (*)(Args...)>
			&& !std::is_function_v<std::remove_reference_t<F>>
			&& std::is_invocable_r_v<R, F&, Args...>)
	constexpr FunctionRef(F&& callable) noexcept
		: _storage{.object = const_cast<void*>(static_cast<void const*>(std::addressof(callable)))}
		, _invoke{+[](Storage s, Args... args) -> R {
			auto& fn = *static_cast<std::remove_reference_t<F>*>(s.object);
			if constexpr (std::is_void_v<R>) {
				fn(Solace::fwd<Args>(args)...);
			} else {
				return fn(Solace::fwd<Args>(args)...);
			}
		}}
	{}

	constexpr explicit operator bool() const noexcept { return _invoke != nullptr; }

	R operator() (Args... args) const {
		return _invoke(_storage, Solace::fwd<Args>(args)...);
	}

private:
	union Storage {
		void* object{nullptr};
		R (*function)(Args...);
	};

	using Invoke = R (*)(Storage, Args...);

	Storage	_storage{};
	Invoke	_invoke{nullptr};
};

}  // namespace kasofs
#endif  // KASOFS_FUNCTIONREF_HPP
