#include "duckdb/common/exception.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <type_traits>

namespace duckdb {

namespace {

struct U256 {
	std::array<uint32_t, 8> w {};

	static U256 Zero() {
		return U256 {};
	}

	static U256 FromU64(uint64_t v) {
		U256 out;
		out.w[0] = static_cast<uint32_t>(v & 0xFFFFFFFFULL);
		out.w[1] = static_cast<uint32_t>(v >> 32);
		return out;
	}

	static U256 FromUHugeint(uhugeint_t v) {
		U256 out;
		out.w[0] = static_cast<uint32_t>(v.lower & 0xFFFFFFFFULL);
		out.w[1] = static_cast<uint32_t>(v.lower >> 32);
		out.w[2] = static_cast<uint32_t>(v.upper & 0xFFFFFFFFULL);
		out.w[3] = static_cast<uint32_t>(v.upper >> 32);
		return out;
	}

	bool IsZero() const {
		for (uint32_t limb : w) {
			if (limb != 0) {
				return false;
			}
		}
		return true;
	}

	bool FitsUHugeint() const {
		return w[4] == 0 && w[5] == 0 && w[6] == 0 && w[7] == 0;
	}

	uhugeint_t ToUHugeint() const {
		uint64_t lower = static_cast<uint64_t>(w[0]) | (static_cast<uint64_t>(w[1]) << 32);
		uint64_t upper = static_cast<uint64_t>(w[2]) | (static_cast<uint64_t>(w[3]) << 32);
		return uhugeint_t(upper, lower);
	}

	bool operator<(const U256 &rhs) const {
		for (int i = 7; i >= 0; i--) {
			if (w[i] != rhs.w[i]) {
				return w[i] < rhs.w[i];
			}
		}
		return false;
	}

	bool operator>=(const U256 &rhs) const {
		return !(*this < rhs);
	}

	bool operator>(const U256 &rhs) const {
		return rhs < *this;
	}

	U256 &operator+=(uint32_t add) {
		uint64_t carry = add;
		for (int i = 0; i < 8 && carry != 0; i++) {
			uint64_t sum = static_cast<uint64_t>(w[i]) + carry;
			w[i] = static_cast<uint32_t>(sum & 0xFFFFFFFFULL);
			carry = sum >> 32;
		}
		return *this;
	}

	U256 operator-(const U256 &rhs) const {
		U256 res;
		uint64_t borrow = 0;
		for (int i = 0; i < 8; i++) {
			uint64_t lhs_val = static_cast<uint64_t>(w[i]);
			uint64_t sub_val = static_cast<uint64_t>(rhs.w[i]) + borrow;
			if (lhs_val >= sub_val) {
				res.w[i] = static_cast<uint32_t>(lhs_val - sub_val);
				borrow = 0;
			} else {
				res.w[i] = static_cast<uint32_t>((1ULL << 32) + lhs_val - sub_val);
				borrow = 1;
			}
		}
		return res;
	}

	U256 &operator-=(const U256 &rhs) {
		*this = *this - rhs;
		return *this;
	}

	uint32_t ShiftLeft1(uint32_t carry_in) {
		uint32_t carry = carry_in & 1U;
		for (int i = 0; i < 8; i++) {
			uint32_t next_carry = w[i] >> 31;
			w[i] = (w[i] << 1) | carry;
			carry = next_carry;
		}
		return carry;
	}

	bool MulU32(uint32_t m) {
		uint64_t carry = 0;
		for (int i = 0; i < 8; i++) {
			uint64_t prod = static_cast<uint64_t>(w[i]) * m + carry;
			w[i] = static_cast<uint32_t>(prod & 0xFFFFFFFFULL);
			carry = prod >> 32;
		}
		return carry == 0;
	}

	bool MulPow10(int exp) {
		while (exp >= 9) {
			if (!MulU32(1000000000U)) {
				return false;
			}
			exp -= 9;
		}
		if (exp > 0) {
			uint32_t m = 1;
			for (int i = 0; i < exp; i++) {
				m *= 10U;
			}
			if (!MulU32(m)) {
				return false;
			}
		}
		return true;
	}

	static U256 Pow10(int exp) {
		U256 res = FromU64(1);
		if (!res.MulPow10(exp)) {
			throw OutOfRangeException("numeric field overflow");
		}
		return res;
	}

	static void DivMod(const U256 &num, const U256 &den, U256 &quot, U256 &rem) {
		quot = Zero();
		rem = Zero();
		for (int bit = 255; bit >= 0; bit--) {
			uint32_t bit_val = (num.w[bit / 32] >> (bit % 32)) & 1U;
			uint32_t carry = rem.ShiftLeft1(bit_val);
			if (carry != 0 || rem >= den) {
				rem -= den;
				quot.w[bit / 32] |= (1U << (bit % 32));
			}
		}
	}
};

static U256 MaxDecimalForWidth(uint8_t width) {
	if (width < 1) {
		width = 1;
	} else if (width > 38) {
		width = 38;
	}
	return U256::Pow10(width) - U256::FromU64(1);
}

template <class OUT_T>
struct HugeintDecimalPhysicalCaster {
	static OUT_T Convert(hugeint_t v) {
		return static_cast<OUT_T>(v.lower);
	}
};

template <>
struct HugeintDecimalPhysicalCaster<hugeint_t> {
	static hugeint_t Convert(hugeint_t v) {
		return v;
	}
};

template <class OUT_T>
static OUT_T CastHugeintToDecimalPhysical(hugeint_t v) {
	return HugeintDecimalPhysicalCaster<OUT_T>::Convert(v);
}

static uhugeint_t AbsHugeint(hugeint_t v) {
	if (v.upper >= 0) {
		return uhugeint_t(static_cast<uint64_t>(v.upper), v.lower);
	}
	uint64_t lo = (~v.lower) + 1ULL;
	uint64_t hi = (~static_cast<uint64_t>(v.upper)) + (lo == 0ULL ? 1ULL : 0ULL);
	return uhugeint_t(hi, lo);
}

static hugeint_t SignedFromUHugeint(uhugeint_t mag, bool negative) {
	if (!negative || (mag.upper == 0 && mag.lower == 0)) {
		return hugeint_t(static_cast<int64_t>(mag.upper), mag.lower);
	}
	uint64_t lo = (~mag.lower) + 1ULL;
	uint64_t hi = (~mag.upper) + (lo == 0ULL ? 1ULL : 0ULL);
	return hugeint_t(static_cast<int64_t>(hi), lo);
}

template <class T>
static void PgSignedIntDivFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<T, T, T>(args.data[0], args.data[1], result, args.size(), [](T a, T b) -> T {
		if (b == 0) {
			throw Exception(ExceptionType::DIVIDE_BY_ZERO, "division by zero");
		}
		if (a == NumericLimits<T>::Minimum() && b == static_cast<T>(-1)) {
			throw OutOfRangeException("integer out of range");
		}
		return static_cast<T>(a / b);
	});
}

static void PgHugeintDivFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<hugeint_t, hugeint_t, hugeint_t>(
	    args.data[0], args.data[1], result, args.size(), [](hugeint_t a, hugeint_t b) -> hugeint_t {
		    if (b.upper == 0 && b.lower == 0) {
			    throw Exception(ExceptionType::DIVIDE_BY_ZERO, "division by zero");
		    }
		    if (a == NumericLimits<hugeint_t>::Minimum() && b == hugeint_t(-1)) {
			    throw OutOfRangeException("integer out of range");
		    }
		    bool neg = (a.upper < 0) != (b.upper < 0);
		    U256 ua = U256::FromUHugeint(AbsHugeint(a));
		    U256 ub = U256::FromUHugeint(AbsHugeint(b));
		    U256 q, r;
		    U256::DivMod(ua, ub, q, r);
		    return SignedFromUHugeint(q.ToUHugeint(), neg);
	    });
}

template <class T>
static void PgUnsignedIntDivFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<T, T, T>(args.data[0], args.data[1], result, args.size(), [](T a, T b) -> T {
		if (b == 0) {
			throw Exception(ExceptionType::DIVIDE_BY_ZERO, "division by zero");
		}
		return static_cast<T>(a / b);
	});
}

static void PgUHugeintDivFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<uhugeint_t, uhugeint_t, uhugeint_t>(
	    args.data[0], args.data[1], result, args.size(), [](uhugeint_t a, uhugeint_t b) -> uhugeint_t {
		    if (b.upper == 0 && b.lower == 0) {
			    throw Exception(ExceptionType::DIVIDE_BY_ZERO, "division by zero");
		    }
		    U256 ua = U256::FromUHugeint(a);
		    U256 ub = U256::FromUHugeint(b);
		    U256 q, r;
		    U256::DivMod(ua, ub, q, r);
		    return q.ToUHugeint();
	    });
}

template <class T>
static void PgFloatDivFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<T, T, T>(args.data[0], args.data[1], result, args.size(), [](T a, T b) -> T {
		if (b == static_cast<T>(0)) {
			throw Exception(ExceptionType::DIVIDE_BY_ZERO, "division by zero");
		}
		T res = a / b;
		if (std::isfinite(a) && std::isfinite(b) && !std::isfinite(res)) {
			throw OutOfRangeException("value out of range: overflow");
		}
		return res;
	});
}

static double PGTimestampRound(double j) {
	return std::nearbyint(j * Interval::MICROS_PER_SEC) / Interval::MICROS_PER_SEC;
}

static bool TryMultiplyIntervalByDouble(interval_t left, double right, interval_t &result) {
	double d = left.months * right;
	if (std::isnan(d) || d < NumericLimits<int32_t>::Minimum() || d > NumericLimits<int32_t>::Maximum()) {
		return false;
	}
	result.months = LossyNumericCast<int32_t>(d);

	d = left.days * right;
	if (std::isnan(d) || d < NumericLimits<int32_t>::Minimum() || d > NumericLimits<int32_t>::Maximum()) {
		return false;
	}
	result.days = LossyNumericCast<int32_t>(d);

	double month_remainder = (left.months * right - result.months) * Interval::DAYS_PER_MONTH;
	month_remainder = PGTimestampRound(month_remainder);
	auto day_remainder = LossyNumericCast<int32_t>(month_remainder);

	double sec_remainder = (left.days * right - result.days + month_remainder - day_remainder) * Interval::SECS_PER_DAY;
	sec_remainder = PGTimestampRound(sec_remainder);

	if (std::fabs(sec_remainder) >= Interval::SECS_PER_DAY) {
		result.days += LossyNumericCast<int32_t>(sec_remainder / Interval::SECS_PER_DAY);
		sec_remainder -= LossyNumericCast<int32_t>(sec_remainder / Interval::SECS_PER_DAY) * Interval::SECS_PER_DAY;
	}

	result.days += day_remainder;
	if (!TryCast::Operation<int64_t, double>(left.micros, d)) {
		return false;
	}
	d = std::nearbyint(d * right + sec_remainder * Interval::MICROS_PER_SEC);
	if (std::isnan(d) || !TryCast::Operation<double, int64_t>(d, result.micros)) {
		return false;
	}
	return true;
}

static void PgIntervalDivFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<interval_t, double, interval_t>(
	    args.data[0], args.data[1], result, args.size(), [](interval_t a, double b) -> interval_t {
		    if (b == 0.0) {
			    throw Exception(ExceptionType::DIVIDE_BY_ZERO, "division by zero");
		    }
		    if (std::isnan(b)) {
			    throw OutOfRangeException("cannot divide interval by NaN");
		    }
		    interval_t out;
		    if (!TryMultiplyIntervalByDouble(a, 1.0 / b, out)) {
			    throw OutOfRangeException("Overflow in INTERVAL division");
		    }
		    return out;
	    });
}

struct PgDecimalDivBindData : public FunctionData {
	uint8_t out_w = 38;
	uint8_t s1 = 0;
	uint8_t s2 = 0;
	uint8_t out_s = 0;

	PgDecimalDivBindData(uint8_t out_w_p, uint8_t s1_p, uint8_t s2_p, uint8_t out_s_p)
	    : out_w(out_w_p), s1(s1_p), s2(s2_p), out_s(out_s_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<PgDecimalDivBindData>(out_w, s1, s2, out_s);
	}

	bool Equals(const FunctionData &other) const override {
		auto &o = other.Cast<PgDecimalDivBindData>();
		return out_w == o.out_w && s1 == o.s1 && s2 == o.s2 && out_s == o.out_s;
	}
};

static void ExtractDecimalDims(const LogicalType &type, uint8_t &width, uint8_t &scale) {
	if (type.id() == LogicalTypeId::UNKNOWN || type.id() == LogicalTypeId::SQLNULL) {
		width = 1;
		scale = 0;
		return;
	}
	if (!type.GetDecimalProperties(width, scale) || width == 0) {
		width = 1;
		scale = 0;
	}
}

template <class OUT_T>
static void PgDecimalDivFunT(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
	auto &bind_data = func_expr.bind_info->Cast<PgDecimalDivBindData>();
	const int k = static_cast<int>(bind_data.out_s) + static_cast<int>(bind_data.s2) - static_cast<int>(bind_data.s1);
	const U256 max_dec = MaxDecimalForWidth(bind_data.out_w);

	BinaryExecutor::Execute<hugeint_t, hugeint_t, OUT_T>(
	    args.data[0], args.data[1], result, args.size(), [&](hugeint_t a, hugeint_t b) -> OUT_T {
		    if (b.upper == 0 && b.lower == 0) {
			    throw Exception(ExceptionType::DIVIDE_BY_ZERO, "division by zero");
		    }
		    bool neg = (a.upper < 0) != (b.upper < 0);
		    U256 num = U256::FromUHugeint(AbsHugeint(a));
		    U256 den = U256::FromUHugeint(AbsHugeint(b));
		    if (k >= 0) {
			    if (!num.MulPow10(k)) {
				    throw OutOfRangeException("numeric field overflow");
			    }
		    } else {
			    if (!den.MulPow10(-k)) {
				    throw OutOfRangeException("numeric field overflow");
			    }
		    }
		    U256 quot, rem;
		    U256::DivMod(num, den, quot, rem);
		    if (!rem.IsZero() && rem >= (den - rem)) {
			    quot += 1;
		    }
		    if (quot > max_dec || !quot.FitsUHugeint()) {
			    throw OutOfRangeException("numeric field overflow");
		    }
		    return CastHugeintToDecimalPhysical<OUT_T>(SignedFromUHugeint(quot.ToUHugeint(), neg));
	    });
}

static unique_ptr<FunctionData> BindPgDecimalDivide(ClientContext &, ScalarFunction &bound_function,
                                                    vector<unique_ptr<Expression>> &arguments) {
	uint8_t w1 = 1, s1 = 0, w2 = 1, s2 = 0;
	ExtractDecimalDims(arguments[0]->return_type, w1, s1);
	ExtractDecimalDims(arguments[1]->return_type, w2, s2);

	int base_int_digits = static_cast<int>(w1 - s1);
	int worst_int_digits = base_int_digits + static_cast<int>(s2);
	int desired_scale = std::max(16, static_cast<int>(s1));
	uint8_t out_s = 0;
	uint8_t out_w = 38;
	if (worst_int_digits + desired_scale <= 38) {
		out_s = static_cast<uint8_t>(desired_scale);
		out_w = static_cast<uint8_t>(std::max(1, worst_int_digits + desired_scale));
	} else {
		int avail_from_base = std::max(0, 38 - base_int_digits);
		int avail_from_worst = std::max(0, 38 - worst_int_digits);
		int keep_scale = std::max(avail_from_worst, std::min(desired_scale, avail_from_base));
		out_s = static_cast<uint8_t>(std::min(desired_scale, keep_scale));
		out_w = 38;
	}

	auto ret_type = LogicalType::DECIMAL(out_w, out_s);
	bound_function.arguments[0] = LogicalType::DECIMAL(38, s1);
	bound_function.arguments[1] = LogicalType::DECIMAL(38, s2);
	bound_function.SetReturnType(ret_type);
	switch (ret_type.InternalType()) {
	case PhysicalType::INT16:
		bound_function.SetFunctionCallback(PgDecimalDivFunT<int16_t>);
		break;
	case PhysicalType::INT32:
		bound_function.SetFunctionCallback(PgDecimalDivFunT<int32_t>);
		break;
	case PhysicalType::INT64:
		bound_function.SetFunctionCallback(PgDecimalDivFunT<int64_t>);
		break;
	default:
		bound_function.SetFunctionCallback(PgDecimalDivFunT<hugeint_t>);
		break;
	}
	return make_uniq<PgDecimalDivBindData>(out_w, s1, s2, out_s);
}

static double RoundDoubleHalfToEven(double x) {
	if (!std::isfinite(x) || std::fabs(x) >= 4503599627370496.0) {
		return x;
	}
	double ax = std::fabs(x);
	double fl = std::floor(ax);
	double diff = ax - fl;
	double res;
	if (diff > 0.5) {
		res = fl + 1.0;
	} else if (diff < 0.5) {
		res = fl;
	} else {
		res = (std::fmod(fl, 2.0) == 0.0) ? fl : (fl + 1.0);
	}
	return std::copysign(res, x);
}

static float RoundFloatHalfToEven(float x) {
	if (!std::isfinite(x) || std::fabs(x) >= 8388608.0f) {
		return x;
	}
	return static_cast<float>(RoundDoubleHalfToEven(static_cast<double>(x)));
}

static void PgRoundDoubleFun(DataChunk &args, ExpressionState &, Vector &result) {
	UnaryExecutor::Execute<double, double>(args.data[0], result, args.size(), RoundDoubleHalfToEven);
}

static void PgRoundFloatFun(DataChunk &args, ExpressionState &, Vector &result) {
	UnaryExecutor::Execute<float, float>(args.data[0], result, args.size(), RoundFloatHalfToEven);
}

template <class T>
static void PgRoundIdentityFun(DataChunk &args, ExpressionState &, Vector &result) {
	UnaryExecutor::Execute<T, T>(args.data[0], result, args.size(), [](T v) -> T { return v; });
}

struct PgDecimalRoundBindData : public FunctionData {
	uint8_t out_w = 38;
	uint8_t scale = 0;
	PgDecimalRoundBindData(uint8_t out_w_p, uint8_t scale_p) : out_w(out_w_p), scale(scale_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<PgDecimalRoundBindData>(out_w, scale);
	}

	bool Equals(const FunctionData &other) const override {
		auto &o = other.Cast<PgDecimalRoundBindData>();
		return out_w == o.out_w && scale == o.scale;
	}
};

template <class OUT_T>
static void PgDecimalRoundFunT(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
	auto &bind_data = func_expr.bind_info->Cast<PgDecimalRoundBindData>();
	uint8_t scale = bind_data.scale;
	if (scale == 0) {
		UnaryExecutor::Execute<hugeint_t, OUT_T>(args.data[0], result, args.size(),
		                                         [](hugeint_t a) -> OUT_T { return CastHugeintToDecimalPhysical<OUT_T>(a); });
		return;
	}
	const U256 pow10 = U256::Pow10(scale);
	const U256 max_dec = MaxDecimalForWidth(bind_data.out_w);
	UnaryExecutor::Execute<hugeint_t, OUT_T>(args.data[0], result, args.size(), [&](hugeint_t a) -> OUT_T {
		bool neg = a.upper < 0;
		U256 abs_a = U256::FromUHugeint(AbsHugeint(a));
		U256 q, r;
		U256::DivMod(abs_a, pow10, q, r);
		if (!r.IsZero() && r >= (pow10 - r)) {
			q += 1;
		}
		if (q > max_dec || !q.FitsUHugeint()) {
			throw OutOfRangeException("numeric field overflow");
		}
		return CastHugeintToDecimalPhysical<OUT_T>(SignedFromUHugeint(q.ToUHugeint(), neg));
	});
}

static unique_ptr<FunctionData> BindPgDecimalRound(ClientContext &, ScalarFunction &bound_function,
                                                   vector<unique_ptr<Expression>> &arguments) {
	uint8_t width = 1, scale = 0;
	ExtractDecimalDims(arguments[0]->return_type, width, scale);
	uint8_t out_w = scale == 0 ? std::max<uint8_t>(1, width)
	                           : static_cast<uint8_t>(std::min(38, std::max(1, static_cast<int>(width - scale) + 1)));
	auto ret_type = LogicalType::DECIMAL(out_w, 0);
	bound_function.arguments[0] = LogicalType::DECIMAL(38, scale);
	bound_function.SetReturnType(ret_type);
	switch (ret_type.InternalType()) {
	case PhysicalType::INT16:
		bound_function.SetFunctionCallback(PgDecimalRoundFunT<int16_t>);
		break;
	case PhysicalType::INT32:
		bound_function.SetFunctionCallback(PgDecimalRoundFunT<int32_t>);
		break;
	case PhysicalType::INT64:
		bound_function.SetFunctionCallback(PgDecimalRoundFunT<int64_t>);
		break;
	default:
		bound_function.SetFunctionCallback(PgDecimalRoundFunT<hugeint_t>);
		break;
	}
	return make_uniq<PgDecimalRoundBindData>(out_w, scale);
}

static string FormatPGCompatTypeName(const LogicalType &t) {
	if (t.id() == LogicalTypeId::DECIMAL) {
		return "numeric";
	}
	return StringUtil::Lower(t.ToString());
}

static void PgCompatTypeOfFun(DataChunk &args, ExpressionState &, Vector &result) {
	Value v(FormatPGCompatTypeName(args.data[0].GetType()));
	result.Reference(v);
}

static unique_ptr<Expression> BindPgCompatTypeOfExpression(FunctionBindExpressionInput &input) {
	auto &return_type = input.children[0]->return_type;
	if (return_type.id() == LogicalTypeId::UNKNOWN || return_type.id() == LogicalTypeId::SQLNULL) {
		return nullptr;
	}
	return make_uniq<BoundConstantExpression>(Value(FormatPGCompatTypeName(return_type)));
}

static ScalarFunction MakeFallibleBinary(vector<LogicalType> args, LogicalType ret, scalar_function_t fn,
                                         bind_scalar_function_t bind = nullptr) {
	ScalarFunction fun(std::move(args), std::move(ret), std::move(fn), bind);
	fun.SetStability(FunctionStability::CONSISTENT);
	fun.SetFallible();
	return fun;
}

} // namespace

void RegisterPgCompatMath(ExtensionLoader &loader) {
	ScalarFunctionSet pg_div("pg_div");
	pg_div.AddFunction(
	    MakeFallibleBinary({LogicalType::TINYINT, LogicalType::TINYINT}, LogicalType::TINYINT, PgSignedIntDivFun<int8_t>));
	pg_div.AddFunction(
	    MakeFallibleBinary({LogicalType::SMALLINT, LogicalType::SMALLINT}, LogicalType::SMALLINT, PgSignedIntDivFun<int16_t>));
	pg_div.AddFunction(
	    MakeFallibleBinary({LogicalType::INTEGER, LogicalType::INTEGER}, LogicalType::INTEGER, PgSignedIntDivFun<int32_t>));
	pg_div.AddFunction(
	    MakeFallibleBinary({LogicalType::BIGINT, LogicalType::BIGINT}, LogicalType::BIGINT, PgSignedIntDivFun<int64_t>));
	pg_div.AddFunction(
	    MakeFallibleBinary({LogicalType::HUGEINT, LogicalType::HUGEINT}, LogicalType::HUGEINT, PgHugeintDivFun));
	pg_div.AddFunction(MakeFallibleBinary({LogicalType::UTINYINT, LogicalType::UTINYINT}, LogicalType::UTINYINT,
	                                      PgUnsignedIntDivFun<uint8_t>));
	pg_div.AddFunction(MakeFallibleBinary({LogicalType::USMALLINT, LogicalType::USMALLINT}, LogicalType::USMALLINT,
	                                      PgUnsignedIntDivFun<uint16_t>));
	pg_div.AddFunction(MakeFallibleBinary({LogicalType::UINTEGER, LogicalType::UINTEGER}, LogicalType::UINTEGER,
	                                      PgUnsignedIntDivFun<uint32_t>));
	pg_div.AddFunction(MakeFallibleBinary({LogicalType::UBIGINT, LogicalType::UBIGINT}, LogicalType::UBIGINT,
	                                      PgUnsignedIntDivFun<uint64_t>));
	pg_div.AddFunction(
	    MakeFallibleBinary({LogicalType::UHUGEINT, LogicalType::UHUGEINT}, LogicalType::UHUGEINT, PgUHugeintDivFun));
	pg_div.AddFunction(
	    MakeFallibleBinary({LogicalType::FLOAT, LogicalType::FLOAT}, LogicalType::FLOAT, PgFloatDivFun<float>));
	pg_div.AddFunction(
	    MakeFallibleBinary({LogicalType::DOUBLE, LogicalType::DOUBLE}, LogicalType::DOUBLE, PgFloatDivFun<double>));
	pg_div.AddFunction(MakeFallibleBinary({LogicalTypeId::DECIMAL, LogicalTypeId::DECIMAL}, LogicalTypeId::DECIMAL,
	                                      nullptr, BindPgDecimalDivide));
	pg_div.AddFunction(
	    MakeFallibleBinary({LogicalType::INTERVAL, LogicalType::DOUBLE}, LogicalType::INTERVAL, PgIntervalDivFun));
	loader.RegisterFunction(std::move(pg_div));

	ScalarFunctionSet pg_round("pg_round");
	auto add_round = [&](LogicalType t, scalar_function_t fn, bind_scalar_function_t bind = nullptr,
	                     bool fallible = false) {
		ScalarFunction fun({t}, t, std::move(fn), bind);
		fun.SetStability(FunctionStability::CONSISTENT);
		if (fallible) {
			fun.SetFallible();
		}
		pg_round.AddFunction(std::move(fun));
	};
	add_round(LogicalType::DOUBLE, PgRoundDoubleFun);
	add_round(LogicalType::FLOAT, PgRoundFloatFun);
	add_round(LogicalTypeId::DECIMAL, nullptr, BindPgDecimalRound, true);
	add_round(LogicalType::TINYINT, PgRoundIdentityFun<int8_t>);
	add_round(LogicalType::SMALLINT, PgRoundIdentityFun<int16_t>);
	add_round(LogicalType::INTEGER, PgRoundIdentityFun<int32_t>);
	add_round(LogicalType::BIGINT, PgRoundIdentityFun<int64_t>);
	add_round(LogicalType::HUGEINT, PgRoundIdentityFun<hugeint_t>);
	add_round(LogicalType::UTINYINT, PgRoundIdentityFun<uint8_t>);
	add_round(LogicalType::USMALLINT, PgRoundIdentityFun<uint16_t>);
	add_round(LogicalType::UINTEGER, PgRoundIdentityFun<uint32_t>);
	add_round(LogicalType::UBIGINT, PgRoundIdentityFun<uint64_t>);
	add_round(LogicalType::UHUGEINT, PgRoundIdentityFun<uhugeint_t>);
	loader.RegisterFunction(std::move(pg_round));

	auto pg_compat_typeof = ScalarFunction("pg_compat_typeof", {LogicalType::ANY}, LogicalType::VARCHAR, PgCompatTypeOfFun);
	pg_compat_typeof.SetStability(FunctionStability::CONSISTENT);
	pg_compat_typeof.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	pg_compat_typeof.SetBindExpressionCallback(BindPgCompatTypeOfExpression);
	loader.RegisterFunction(std::move(pg_compat_typeof));
}

} // namespace duckdb
