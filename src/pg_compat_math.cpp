#include "duckdb/common/exception.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/operator/add.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/operator/multiply.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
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

	static U256 MulUHugeint(uhugeint_t a, uhugeint_t b) {
		uint32_t al[4] = {
		    static_cast<uint32_t>(a.lower & 0xFFFFFFFFULL),
		    static_cast<uint32_t>(a.lower >> 32),
		    static_cast<uint32_t>(a.upper & 0xFFFFFFFFULL),
		    static_cast<uint32_t>(a.upper >> 32),
		};
		uint32_t bl[4] = {
		    static_cast<uint32_t>(b.lower & 0xFFFFFFFFULL),
		    static_cast<uint32_t>(b.lower >> 32),
		    static_cast<uint32_t>(b.upper & 0xFFFFFFFFULL),
		    static_cast<uint32_t>(b.upper >> 32),
		};
		U256 out;
		for (int i = 0; i < 4; i++) {
			uint64_t carry = 0;
			for (int j = 0; j < 4; j++) {
				uint64_t sum = static_cast<uint64_t>(out.w[i + j]) + static_cast<uint64_t>(al[i]) * bl[j] + carry;
				out.w[i + j] = static_cast<uint32_t>(sum & 0xFFFFFFFFULL);
				carry = sum >> 32;
			}
			for (int k = i + 4; k < 8 && carry != 0; k++) {
				uint64_t sum = static_cast<uint64_t>(out.w[k]) + carry;
				out.w[k] = static_cast<uint32_t>(sum & 0xFFFFFFFFULL);
				carry = sum >> 32;
			}
		}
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

	bool AddU256(const U256 &rhs) {
		uint64_t carry = 0;
		for (int i = 0; i < 8; i++) {
			uint64_t sum = static_cast<uint64_t>(w[i]) + static_cast<uint64_t>(rhs.w[i]) + carry;
			w[i] = static_cast<uint32_t>(sum & 0xFFFFFFFFULL);
			carry = sum >> 32;
		}
		return carry == 0;
	}

	bool MulU64(uint64_t m) {
		uint32_t lo = static_cast<uint32_t>(m & 0xFFFFFFFFULL);
		uint32_t hi = static_cast<uint32_t>(m >> 32);
		U256 out;
		for (int i = 0; i < 8; i++) {
			uint64_t p0 = static_cast<uint64_t>(w[i]) * lo;
			uint64_t p1 = static_cast<uint64_t>(w[i]) * hi;
			uint64_t c = p0 & 0xFFFFFFFFULL;
			uint64_t sum0 = static_cast<uint64_t>(out.w[i]) + c;
			out.w[i] = static_cast<uint32_t>(sum0 & 0xFFFFFFFFULL);
			uint64_t carry = (sum0 >> 32) + (p0 >> 32) + (p1 & 0xFFFFFFFFULL);
			uint64_t hi_carry = p1 >> 32;
			for (int j = i + 1; j < 8 && (carry != 0 || hi_carry != 0); j++) {
				uint64_t cur = static_cast<uint64_t>(out.w[j]) + carry;
				out.w[j] = static_cast<uint32_t>(cur & 0xFFFFFFFFULL);
				carry = (cur >> 32) + hi_carry;
				hi_carry = 0;
			}
			if (carry != 0 || hi_carry != 0) {
				return false;
			}
		}
		*this = out;
		return true;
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
		int64_t extra_days = LossyNumericCast<int64_t>(sec_remainder / Interval::SECS_PER_DAY);
		int64_t next_days = static_cast<int64_t>(result.days) + extra_days;
		if (next_days < NumericLimits<int32_t>::Minimum() || next_days > NumericLimits<int32_t>::Maximum()) {
			return false;
		}
		result.days = static_cast<int32_t>(next_days);
		sec_remainder -= static_cast<double>(extra_days) * Interval::SECS_PER_DAY;
	}

	int64_t final_days = static_cast<int64_t>(result.days) + static_cast<int64_t>(day_remainder);
	if (final_days < NumericLimits<int32_t>::Minimum() || final_days > NumericLimits<int32_t>::Maximum()) {
		return false;
	}
	result.days = static_cast<int32_t>(final_days);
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
		    if (a.months == 0 && a.days == 0 && a.micros == 0) {
			    return a;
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
	if (type.id() == LogicalTypeId::UNKNOWN) {
		throw ParameterNotResolvedException();
	}
	if (type.id() == LogicalTypeId::SQLNULL) {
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
	auto &bind_data = func_expr.BindInfo()->Cast<PgDecimalDivBindData>();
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

static void ResolvePgDecimalDivideTypes(ResolveScalarFunctionTypesInput &input) {
	auto &bound_function = input.GetBoundFunction();
	uint8_t w1 = 1, s1 = 0, w2 = 1, s2 = 0;
	ExtractDecimalDims(input.GetArgumentType(0), w1, s1);
	ExtractDecimalDims(input.GetArgumentType(1), w2, s2);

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
	bound_function.GetArguments()[0] = LogicalType::DECIMAL(38, s1);
	bound_function.GetArguments()[1] = LogicalType::DECIMAL(38, s2);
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
}

static unique_ptr<FunctionData> BindPgDecimalDivide(BindScalarFunctionInput &input) {
	auto &bound_function = input.GetBoundFunction();
	auto s1 = DecimalType::GetScale(bound_function.GetArguments()[0]);
	auto s2 = DecimalType::GetScale(bound_function.GetArguments()[1]);
	auto out_w = DecimalType::GetWidth(bound_function.GetReturnType());
	auto out_s = DecimalType::GetScale(bound_function.GetReturnType());
	return make_uniq<PgDecimalDivBindData>(out_w, s1, s2, out_s);
}

template <class T>
static void PgIntMulFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<T, T, T>(args.data[0], args.data[1], result, args.size(), [](T a, T b) -> T {
		T out;
		if (!TryMultiplyOperator::Operation<T, T, T>(a, b, out)) {
			throw OutOfRangeException("integer out of range");
		}
		return out;
	});
}

template <class T>
static void PgFloatMulFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<T, T, T>(args.data[0], args.data[1], result, args.size(), [](T a, T b) -> T {
		T res = a * b;
		if (std::isfinite(a) && std::isfinite(b) && !std::isfinite(res)) {
			throw OutOfRangeException("value out of range: overflow");
		}
		return res;
	});
}

static interval_t MultiplyIntervalByInt64Checked(interval_t iv, int64_t factor) {
	interval_t out;
	int64_t months64 = 0;
	int64_t days64 = 0;
	if (!TryMultiplyOperator::Operation<int64_t, int64_t, int64_t>(static_cast<int64_t>(iv.months), factor, months64) ||
	    months64 < NumericLimits<int32_t>::Minimum() || months64 > NumericLimits<int32_t>::Maximum()) {
		throw OutOfRangeException("Overflow in INTERVAL multiplication");
	}
	if (!TryMultiplyOperator::Operation<int64_t, int64_t, int64_t>(static_cast<int64_t>(iv.days), factor, days64) ||
	    days64 < NumericLimits<int32_t>::Minimum() || days64 > NumericLimits<int32_t>::Maximum()) {
		throw OutOfRangeException("Overflow in INTERVAL multiplication");
	}
	if (!TryMultiplyOperator::Operation<int64_t, int64_t, int64_t>(iv.micros, factor, out.micros)) {
		throw OutOfRangeException("Overflow in INTERVAL multiplication");
	}
	out.months = static_cast<int32_t>(months64);
	out.days = static_cast<int32_t>(days64);
	return out;
}

static void PgIntervalIntMulFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<interval_t, int64_t, interval_t>(
	    args.data[0], args.data[1], result, args.size(),
	    [](interval_t iv, int64_t factor) -> interval_t { return MultiplyIntervalByInt64Checked(iv, factor); });
}

static void PgIntIntervalMulFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<int64_t, interval_t, interval_t>(
	    args.data[0], args.data[1], result, args.size(),
	    [](int64_t factor, interval_t iv) -> interval_t { return MultiplyIntervalByInt64Checked(iv, factor); });
}

static void PgIntervalDoubleMulFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<interval_t, double, interval_t>(
	    args.data[0], args.data[1], result, args.size(), [](interval_t iv, double factor) -> interval_t {
		    if (std::isnan(factor)) {
			    throw OutOfRangeException("cannot multiply interval by NaN");
		    }
		    interval_t out;
		    if (!TryMultiplyIntervalByDouble(iv, factor, out)) {
			    throw OutOfRangeException("Overflow in INTERVAL multiplication");
		    }
		    return out;
	    });
}

static void PgDoubleIntervalMulFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<double, interval_t, interval_t>(
	    args.data[0], args.data[1], result, args.size(), [](double factor, interval_t iv) -> interval_t {
		    if (std::isnan(factor)) {
			    throw OutOfRangeException("cannot multiply interval by NaN");
		    }
		    interval_t out;
		    if (!TryMultiplyIntervalByDouble(iv, factor, out)) {
			    throw OutOfRangeException("Overflow in INTERVAL multiplication");
		    }
		    return out;
	    });
}

struct PgDecimalMulBindData : public FunctionData {
	uint8_t out_w = 38;
	uint8_t shift_down = 0;

	PgDecimalMulBindData(uint8_t out_w_p, uint8_t shift_down_p) : out_w(out_w_p), shift_down(shift_down_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<PgDecimalMulBindData>(out_w, shift_down);
	}

	bool Equals(const FunctionData &other) const override {
		auto &o = other.Cast<PgDecimalMulBindData>();
		return out_w == o.out_w && shift_down == o.shift_down;
	}
};

template <class OUT_T>
static void PgDecimalMulFunT(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
	auto &bind_data = func_expr.BindInfo()->Cast<PgDecimalMulBindData>();
	const U256 max_dec = MaxDecimalForWidth(bind_data.out_w);
	const bool do_shift = bind_data.shift_down > 0;
	const U256 den = do_shift ? U256::Pow10(bind_data.shift_down) : U256::Zero();

	BinaryExecutor::Execute<hugeint_t, hugeint_t, OUT_T>(
	    args.data[0], args.data[1], result, args.size(), [&](hugeint_t a, hugeint_t b) -> OUT_T {
		    bool neg = (a.upper < 0) != (b.upper < 0);
		    U256 prod = U256::MulUHugeint(AbsHugeint(a), AbsHugeint(b));
		    if (do_shift) {
			    U256 quot, rem;
			    U256::DivMod(prod, den, quot, rem);
			    if (!rem.IsZero() && rem >= (den - rem)) {
				    quot += 1;
			    }
			    prod = quot;
		    }
		    if (prod > max_dec || !prod.FitsUHugeint()) {
			    throw OutOfRangeException("numeric field overflow");
		    }
		    return CastHugeintToDecimalPhysical<OUT_T>(SignedFromUHugeint(prod.ToUHugeint(), neg));
	    });
}

static void ResolvePgDecimalMultiplyTypes(ResolveScalarFunctionTypesInput &input) {
	auto &bound_function = input.GetBoundFunction();
	uint8_t w1 = 1, s1 = 0, w2 = 1, s2 = 0;
	ExtractDecimalDims(input.GetArgumentType(0), w1, s1);
	ExtractDecimalDims(input.GetArgumentType(1), w2, s2);

	int exact_w = static_cast<int>(w1) + static_cast<int>(w2);
	int exact_s = static_cast<int>(s1) + static_cast<int>(s2);
	uint8_t out_w = 38;
	uint8_t out_s = 0;
	if (exact_w <= 38) {
		out_w = static_cast<uint8_t>(std::max(1, exact_w));
		out_s = static_cast<uint8_t>(exact_s);
	} else {
		out_w = 38;
		int int_digits = std::max(0, static_cast<int>(w1) - static_cast<int>(s1)) +
		                 std::max(0, static_cast<int>(w2) - static_cast<int>(s2));
		int avail_s = std::max(0, 38 - int_digits);
		int desired_s = std::min(exact_s, std::max(16, std::min(20, static_cast<int>(std::max(s1, s2)))));
		out_s = static_cast<uint8_t>(std::min(exact_s, std::max(avail_s, desired_s)));
	}

	auto ret_type = LogicalType::DECIMAL(out_w, out_s);
	bound_function.GetArguments()[0] = LogicalType::DECIMAL(38, s1);
	bound_function.GetArguments()[1] = LogicalType::DECIMAL(38, s2);
	bound_function.SetReturnType(ret_type);
	switch (ret_type.InternalType()) {
	case PhysicalType::INT16:
		bound_function.SetFunctionCallback(PgDecimalMulFunT<int16_t>);
		break;
	case PhysicalType::INT32:
		bound_function.SetFunctionCallback(PgDecimalMulFunT<int32_t>);
		break;
	case PhysicalType::INT64:
		bound_function.SetFunctionCallback(PgDecimalMulFunT<int64_t>);
		break;
	default:
		bound_function.SetFunctionCallback(PgDecimalMulFunT<hugeint_t>);
		break;
	}
}

static unique_ptr<FunctionData> BindPgDecimalMultiply(BindScalarFunctionInput &input) {
	auto &bound_function = input.GetBoundFunction();
	auto s1 = DecimalType::GetScale(bound_function.GetArguments()[0]);
	auto s2 = DecimalType::GetScale(bound_function.GetArguments()[1]);
	auto out_w = DecimalType::GetWidth(bound_function.GetReturnType());
	auto out_s = DecimalType::GetScale(bound_function.GetReturnType());
	uint8_t shift_down = static_cast<uint8_t>((static_cast<int>(s1) + static_cast<int>(s2)) - static_cast<int>(out_s));
	return make_uniq<PgDecimalMulBindData>(out_w, shift_down);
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
	auto &bind_data = func_expr.BindInfo()->Cast<PgDecimalRoundBindData>();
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

static void ResolvePgDecimalRoundTypes(ResolveScalarFunctionTypesInput &input) {
	auto &bound_function = input.GetBoundFunction();
	uint8_t width = 1, scale = 0;
	ExtractDecimalDims(input.GetArgumentType(0), width, scale);
	uint8_t out_w = scale == 0 ? std::max<uint8_t>(1, width)
	                           : static_cast<uint8_t>(std::min(38, std::max(1, static_cast<int>(width - scale) + 1)));
	auto ret_type = LogicalType::DECIMAL(out_w, 0);
	bound_function.GetArguments()[0] = LogicalType::DECIMAL(38, scale);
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
}

static unique_ptr<FunctionData> BindPgDecimalRound(BindScalarFunctionInput &input) {
	auto &bound_function = input.GetBoundFunction();
	auto out_w = DecimalType::GetWidth(bound_function.GetReturnType());
	auto scale = DecimalType::GetScale(bound_function.GetArguments()[0]);
	return make_uniq<PgDecimalRoundBindData>(out_w, scale);
}

static string FormatPGCompatTypeName(const LogicalType &t) {
	if (t.id() == LogicalTypeId::DECIMAL || t.id() == LogicalTypeId::HUGEINT || t.id() == LogicalTypeId::UHUGEINT) {
		return "numeric";
	}
	return StringUtil::Lower(t.ToString());
}

static void PgCompatTypeOfFun(DataChunk &args, ExpressionState &, Vector &result) {
	Value v(FormatPGCompatTypeName(args.data[0].GetType()));
	result.Reference(v, count_t(args.size()));
}

static unique_ptr<Expression> BindPgCompatTypeOfExpression(FunctionBindExpressionInput &input) {
	auto &return_type = input.children[0]->GetReturnType();
	if (return_type.id() == LogicalTypeId::UNKNOWN || return_type.id() == LogicalTypeId::SQLNULL) {
		return nullptr;
	}
	return make_uniq<BoundConstantExpression>(Value(FormatPGCompatTypeName(return_type)));
}

struct S256 {
	bool neg = false;
	U256 mag {};

	void Reset() {
		neg = false;
		mag = U256::Zero();
	}

	void AddSigned(bool rhs_neg, const U256 &rhs_mag) {
		if (rhs_mag.IsZero()) {
			return;
		}
		if (mag.IsZero()) {
			neg = rhs_neg;
			mag = rhs_mag;
			return;
		}
		if (neg == rhs_neg) {
			if (!mag.AddU256(rhs_mag)) {
				throw OutOfRangeException("numeric field overflow");
			}
			return;
		}
		if (mag >= rhs_mag) {
			mag -= rhs_mag;
			if (mag.IsZero()) {
				neg = false;
			}
		} else {
			mag = rhs_mag - mag;
			neg = rhs_neg;
		}
	}

	void AddScaledValue(hugeint_t v, uint64_t count) {
		if (count == 0) {
			return;
		}
		U256 rhs_mag = U256::FromUHugeint(AbsHugeint(v));
		if (rhs_mag.IsZero()) {
			return;
		}
		if (!rhs_mag.MulU64(count)) {
			throw OutOfRangeException("numeric field overflow");
		}
		AddSigned(v.upper < 0, rhs_mag);
	}

	void AddScaledValue(uhugeint_t v, uint64_t count) {
		if (count == 0) {
			return;
		}
		U256 rhs_mag = U256::FromUHugeint(v);
		if (rhs_mag.IsZero()) {
			return;
		}
		if (!rhs_mag.MulU64(count)) {
			throw OutOfRangeException("numeric field overflow");
		}
		AddSigned(false, rhs_mag);
	}

	template <class T>
	void AddScaledValue(const T &v, uint64_t count) {
		if (count == 0 || v == 0) {
			return;
		}
		bool rhs_neg = false;
		U256 rhs_mag;
		if (std::is_signed<T>::value) {
			int64_t iv = static_cast<int64_t>(v);
			rhs_neg = (iv < 0);
			rhs_mag = U256::FromU64(iv >= 0 ? static_cast<uint64_t>(iv) : static_cast<uint64_t>(-(iv + 1)) + 1ULL);
		} else {
			rhs_neg = false;
			rhs_mag = U256::FromU64(static_cast<uint64_t>(v));
		}
		if (!rhs_mag.MulU64(count)) {
			throw OutOfRangeException("numeric field overflow");
		}
		AddSigned(rhs_neg, rhs_mag);
	}

	void Combine(const S256 &other) {
		AddSigned(other.neg, other.mag);
	}
};

struct PgExactSumState {
	bool isset;
	S256 acc;
};

struct PgExactSumBase {
	static void Initialize(PgExactSumState &state) {
		state.isset = false;
		state.acc.Reset();
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void Operation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &) {
		state.isset = true;
		state.acc.AddScaledValue(input, 1ULL);
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void ConstantOperation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &, idx_t count) {
		if (count == 0) {
			return;
		}
		state.isset = true;
		state.acc.AddScaledValue(input, static_cast<uint64_t>(count));
	}

	template <class STATE, class OP>
	static void Combine(const STATE &source, STATE &target, AggregateInputData &) {
		if (!source.isset) {
			return;
		}
		if (!target.isset) {
			target = source;
			return;
		}
		target.acc.Combine(source.acc);
	}

	static bool IgnoreNull() {
		return true;
	}
};

struct PgSumToBigintOp : public PgExactSumBase {
	template <class RESULT_TYPE, class STATE>
	static void Finalize(STATE &state, RESULT_TYPE &target, AggregateFinalizeData &finalize_data) {
		if (!state.isset) {
			finalize_data.ReturnNull();
			return;
		}
		const U256 max_pos = U256::FromU64(static_cast<uint64_t>(NumericLimits<int64_t>::Maximum()));
		const U256 max_neg_mag = U256::FromU64(static_cast<uint64_t>(NumericLimits<int64_t>::Maximum()) + 1ULL);
		if (!state.acc.neg) {
			if (state.acc.mag > max_pos) {
				throw OutOfRangeException("bigint out of range");
			}
			target = static_cast<int64_t>(state.acc.mag.ToUHugeint().lower);
		} else {
			if (state.acc.mag > max_neg_mag) {
				throw OutOfRangeException("bigint out of range");
			}
			uint64_t lo = state.acc.mag.ToUHugeint().lower;
			if (lo == (static_cast<uint64_t>(NumericLimits<int64_t>::Maximum()) + 1ULL)) {
				target = NumericLimits<int64_t>::Minimum();
			} else {
				target = -static_cast<int64_t>(lo);
			}
		}
	}
};

struct PgSumToDecimalOp : public PgExactSumBase {
	template <class RESULT_TYPE, class STATE>
	static void Finalize(STATE &state, RESULT_TYPE &target, AggregateFinalizeData &finalize_data) {
		if (!state.isset) {
			finalize_data.ReturnNull();
			return;
		}
		const U256 max_dec = MaxDecimalForWidth(38);
		if (state.acc.mag > max_dec || !state.acc.mag.FitsUHugeint()) {
			throw OutOfRangeException("numeric field overflow");
		}
		target = SignedFromUHugeint(state.acc.mag.ToUHugeint(), state.acc.neg);
	}
};

template <class T>
struct PgFloatSumState {
	bool isset;
	bool has_nonfinite;
	T val;
};

struct PgFloatSumOp {
	template <class STATE>
	static void Initialize(STATE &state) {
		state.isset = false;
		state.has_nonfinite = false;
		state.val = 0;
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void Operation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &) {
		if (!std::isfinite(input)) {
			state.has_nonfinite = true;
		}
		if (!state.isset) {
			state.isset = true;
			state.val = input;
		} else {
			state.val += input;
		}
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void ConstantOperation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &, idx_t count) {
		if (count == 0) {
			return;
		}
		if (!std::isfinite(input)) {
			state.has_nonfinite = true;
		}
		INPUT_TYPE scaled = input * static_cast<INPUT_TYPE>(count);
		if (!state.isset) {
			state.isset = true;
			state.val = scaled;
		} else {
			state.val += scaled;
		}
	}

	template <class STATE, class OP>
	static void Combine(const STATE &source, STATE &target, AggregateInputData &) {
		if (!source.isset) {
			return;
		}
		if (!target.isset) {
			target = source;
		} else {
			target.has_nonfinite = target.has_nonfinite || source.has_nonfinite;
			target.val += source.val;
		}
	}

	template <class RESULT_TYPE, class STATE>
	static void Finalize(STATE &state, RESULT_TYPE &target, AggregateFinalizeData &finalize_data) {
		if (!state.isset) {
			finalize_data.ReturnNull();
		} else {
			if (!std::isfinite(state.val) && !state.has_nonfinite) {
				throw OutOfRangeException("value out of range: overflow");
			}
			target = state.val;
		}
	}

	static bool IgnoreNull() {
		return true;
	}
};

struct PgIntervalSumState {
	bool isset;
	interval_t val;
};

struct PgIntervalSumOp {
	static void Initialize(PgIntervalSumState &state) {
		state.isset = false;
		state.val.months = 0;
		state.val.days = 0;
		state.val.micros = 0;
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void Operation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &) {
		if (!state.isset) {
			state.isset = true;
			state.val = input;
		} else {
			state.val = AddOperator::Operation<interval_t, interval_t, interval_t>(state.val, input);
		}
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void ConstantOperation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &, idx_t count) {
		if (count == 0) {
			return;
		}
		const auto count64 = Cast::Operation<idx_t, int64_t>(count);
		interval_t scaled = MultiplyOperator::Operation<interval_t, int64_t, interval_t>(input, count64);
		if (!state.isset) {
			state.isset = true;
			state.val = scaled;
		} else {
			state.val = AddOperator::Operation<interval_t, interval_t, interval_t>(state.val, scaled);
		}
	}

	template <class STATE, class OP>
	static void Combine(const STATE &source, STATE &target, AggregateInputData &) {
		if (!source.isset) {
			return;
		}
		if (!target.isset) {
			target = source;
		} else {
			target.val = AddOperator::Operation<interval_t, interval_t, interval_t>(target.val, source.val);
		}
	}

	template <class RESULT_TYPE, class STATE>
	static void Finalize(STATE &state, RESULT_TYPE &target, AggregateFinalizeData &finalize_data) {
		if (!state.isset) {
			finalize_data.ReturnNull();
		} else {
			target = state.val;
		}
	}

	static bool IgnoreNull() {
		return true;
	}
};

static unique_ptr<FunctionData> BindPgDecimalSum(BindAggregateFunctionInput &input) {
	auto &function = input.GetBoundFunction();
	auto &arguments = input.GetArguments();
	uint8_t w = 1, s = 0;
	ExtractDecimalDims(arguments[0]->GetReturnType(), w, s);
	auto dec_type = LogicalType::DECIMAL(38, s);
	auto impl =
	    AggregateFunction::UnaryAggregate<PgExactSumState, hugeint_t, hugeint_t, PgSumToDecimalOp>(dec_type, dec_type);
	impl.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	auto orig_name = function.GetName();
	function.ReplaceImplementation(impl);
	function.SetName(std::move(orig_name));
	function.GetArguments()[0] = dec_type;
	function.SetReturnType(dec_type);
	return nullptr;
}

struct PgExactAvgState {
	uint64_t count;
	S256 acc;
};

struct PgExactAvgBindData : public FunctionData {
	uint8_t out_w = 38;
	uint8_t scale_diff = 16;

	PgExactAvgBindData(uint8_t out_w_p, uint8_t scale_diff_p) : out_w(out_w_p), scale_diff(scale_diff_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<PgExactAvgBindData>(out_w, scale_diff);
	}

	bool Equals(const FunctionData &other) const override {
		auto &o = other.Cast<PgExactAvgBindData>();
		return out_w == o.out_w && scale_diff == o.scale_diff;
	}
};

static void ComputePgAvgDims(int int_digits, int in_s, uint8_t &out_w, uint8_t &out_s) {
	int desired_s = std::max(16, in_s);
	int avail_s = std::max(0, 38 - int_digits);
	out_s = static_cast<uint8_t>(std::min(desired_s, avail_s));
	out_w = static_cast<uint8_t>(std::max(19, std::min(38, int_digits + static_cast<int>(out_s))));
}

struct PgExactAvgOp {
	static void Initialize(PgExactAvgState &state) {
		state.count = 0;
		state.acc.Reset();
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void Operation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &) {
		state.count += 1ULL;
		state.acc.AddScaledValue(input, 1ULL);
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void ConstantOperation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &, idx_t count) {
		if (count == 0) {
			return;
		}
		uint64_t c = static_cast<uint64_t>(count);
		state.count += c;
		state.acc.AddScaledValue(input, c);
	}

	template <class STATE, class OP>
	static void Combine(const STATE &source, STATE &target, AggregateInputData &) {
		if (source.count == 0) {
			return;
		}
		target.count += source.count;
		target.acc.Combine(source.acc);
	}

	template <class RESULT_TYPE, class STATE>
	static void Finalize(STATE &state, RESULT_TYPE &target, AggregateFinalizeData &finalize_data) {
		if (state.count == 0) {
			finalize_data.ReturnNull();
			return;
		}
		auto &bind_data = finalize_data.input.bind_data->Cast<PgExactAvgBindData>();
		U256 den = U256::FromU64(state.count);
		U256 q_int, r_int;
		U256::DivMod(state.acc.mag, den, q_int, r_int);
		if (bind_data.scale_diff > 0) {
			if (!q_int.MulPow10(bind_data.scale_diff) || !r_int.MulPow10(bind_data.scale_diff)) {
				throw OutOfRangeException("numeric field overflow");
			}
		}
		U256 q_frac, r_frac;
		U256::DivMod(r_int, den, q_frac, r_frac);
		if (!r_frac.IsZero() && r_frac >= (den - r_frac)) {
			q_frac += 1;
		}
		if (!q_int.AddU256(q_frac)) {
			throw OutOfRangeException("numeric field overflow");
		}
		const U256 max_dec = MaxDecimalForWidth(bind_data.out_w);
		if (q_int > max_dec || !q_int.FitsUHugeint()) {
			throw OutOfRangeException("numeric field overflow");
		}
		target = SignedFromUHugeint(q_int.ToUHugeint(), state.acc.neg);
	}

	static bool IgnoreNull() {
		return true;
	}
};

struct PgDoubleAvgState {
	uint64_t count;
	double val;
	bool has_nonfinite;
};

struct PgDoubleAvgOp {
	static void Initialize(PgDoubleAvgState &state) {
		state.count = 0;
		state.val = 0.0;
		state.has_nonfinite = false;
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void Operation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &) {
		double x = static_cast<double>(input);
		if (!std::isfinite(x)) {
			state.has_nonfinite = true;
		}
		state.count += 1ULL;
		state.val += x;
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void ConstantOperation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &, idx_t count) {
		if (count == 0) {
			return;
		}
		double x = static_cast<double>(input);
		if (!std::isfinite(x)) {
			state.has_nonfinite = true;
		}
		state.count += static_cast<uint64_t>(count);
		state.val += x * static_cast<double>(count);
	}

	template <class STATE, class OP>
	static void Combine(const STATE &source, STATE &target, AggregateInputData &) {
		if (source.count == 0) {
			return;
		}
		target.count += source.count;
		target.val += source.val;
		target.has_nonfinite = target.has_nonfinite || source.has_nonfinite;
	}

	template <class RESULT_TYPE, class STATE>
	static void Finalize(STATE &state, RESULT_TYPE &target, AggregateFinalizeData &finalize_data) {
		if (state.count == 0) {
			finalize_data.ReturnNull();
		} else {
			double res = state.val / static_cast<double>(state.count);
			if (!std::isfinite(res) && !state.has_nonfinite) {
				throw OutOfRangeException("value out of range: overflow");
			}
			target = res;
		}
	}

	static bool IgnoreNull() {
		return true;
	}
};

struct PgIntervalAvgState {
	int64_t count;
	interval_t val;
};

struct PgIntervalAvgOp {
	static void Initialize(PgIntervalAvgState &state) {
		state.count = 0;
		state.val.months = 0;
		state.val.days = 0;
		state.val.micros = 0;
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void Operation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &) {
		state.count += 1;
		state.val = AddOperator::Operation<interval_t, interval_t, interval_t>(state.val, input);
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void ConstantOperation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &, idx_t count) {
		if (count == 0) {
			return;
		}
		const auto count64 = Cast::Operation<idx_t, int64_t>(count);
		interval_t scaled = MultiplyOperator::Operation<interval_t, int64_t, interval_t>(input, count64);
		state.count += count64;
		state.val = AddOperator::Operation<interval_t, interval_t, interval_t>(state.val, scaled);
	}

	template <class STATE, class OP>
	static void Combine(const STATE &source, STATE &target, AggregateInputData &) {
		if (source.count == 0) {
			return;
		}
		target.count += source.count;
		target.val = AddOperator::Operation<interval_t, interval_t, interval_t>(target.val, source.val);
	}

	template <class RESULT_TYPE, class STATE>
	static void Finalize(STATE &state, RESULT_TYPE &target, AggregateFinalizeData &finalize_data) {
		if (state.count == 0) {
			finalize_data.ReturnNull();
			return;
		}
		const auto &value = state.val;
		const auto count = state.count;

		target.months = value.months / count;
		auto months_remainder = value.months % count;

		target.days = value.days / count;
		auto days_remainder = value.days % count;

		target.micros = value.micros / count;
		auto micros_remainder = value.micros % count;

		months_remainder *= Interval::DAYS_PER_MONTH;
		target.days += months_remainder / count;
		days_remainder += months_remainder % count;

		const hugeint_t shifted =
		    hugeint_t(days_remainder) * hugeint_t(Interval::MICROS_PER_DAY) + hugeint_t(micros_remainder);
		target.micros += Hugeint::Cast<int64_t>(shifted / hugeint_t(count));
	}

	static bool IgnoreNull() {
		return true;
	}
};

template <int INT_DIGITS>
static unique_ptr<FunctionData> BindPgIntAvg(BindAggregateFunctionInput &input) {
	auto &bound_fn = input.GetBoundFunction();
	uint8_t out_w = 38;
	uint8_t out_s = 16;
	ComputePgAvgDims(INT_DIGITS, 0, out_w, out_s);
	bound_fn.SetReturnType(LogicalType::DECIMAL(out_w, out_s));
	return make_uniq<PgExactAvgBindData>(out_w, out_s);
}

template <class INPUT_TYPE, int INT_DIGITS>
static AggregateFunction MakePgIntAvgAggregate(const LogicalType &arg_type) {
	uint8_t out_w = 38;
	uint8_t out_s = 16;
	ComputePgAvgDims(INT_DIGITS, 0, out_w, out_s);
	auto ret_type = LogicalType::DECIMAL(out_w, out_s);
	auto fn = AggregateFunction::UnaryAggregate<PgExactAvgState, INPUT_TYPE, hugeint_t, PgExactAvgOp>(arg_type, ret_type);
	fn.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	fn.SetBindCallback(BindPgIntAvg<INT_DIGITS>);
	return fn;
}

static unique_ptr<FunctionData> BindPgDecimalAvg(BindAggregateFunctionInput &input) {
	auto &function = input.GetBoundFunction();
	auto &arguments = input.GetArguments();
	uint8_t w = 1, s = 0;
	ExtractDecimalDims(arguments[0]->GetReturnType(), w, s);
	int int_digits = std::max(0, static_cast<int>(w) - static_cast<int>(s));
	uint8_t out_w = 38, out_s = s;
	ComputePgAvgDims(int_digits, s, out_w, out_s);
	uint8_t scale_diff = static_cast<uint8_t>(std::max(0, static_cast<int>(out_s) - static_cast<int>(s)));
	auto in_type = LogicalType::DECIMAL(38, s);
	auto ret_type = LogicalType::DECIMAL(out_w, out_s);
	auto impl =
	    AggregateFunction::UnaryAggregate<PgExactAvgState, hugeint_t, hugeint_t, PgExactAvgOp>(in_type, ret_type);
	impl.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	auto orig_name = function.GetName();
	function.ReplaceImplementation(impl);
	function.SetName(std::move(orig_name));
	function.GetArguments()[0] = in_type;
	function.SetReturnType(ret_type);
	return make_uniq<PgExactAvgBindData>(out_w, scale_diff);
}

struct PgStatsState {
	uint64_t count;
	alignas(8) uint8_t mean_bytes[sizeof(long double)];
	alignas(8) uint8_t m2_bytes[sizeof(long double)];
	uhugeint_t anchor;
	bool has_anchor;
	bool is_unsigned_anchor;
	bool has_nonfinite;
};

static_assert(alignof(PgStatsState) <= 8, "DuckDB aggregate state must be <= 8-byte aligned");

static inline long double LoadLongDouble(const uint8_t *bytes) {
	long double out;
	std::memcpy(&out, bytes, sizeof(long double));
	return out;
}

static inline void StoreLongDouble(uint8_t *bytes, long double val) {
	std::memcpy(bytes, &val, sizeof(long double));
}

static inline long double StatsInputToLongDouble(hugeint_t v) {
	uhugeint_t u = AbsHugeint(v);
	long double mag =
	    static_cast<long double>(u.upper) * 18446744073709551616.0L + static_cast<long double>(u.lower);
	return v.upper < 0 ? -mag : mag;
}

static inline long double StatsInputToLongDouble(uhugeint_t v) {
	return static_cast<long double>(v.upper) * 18446744073709551616.0L + static_cast<long double>(v.lower);
}

template <class T>
static inline long double StatsInputToLongDouble(const T &v) {
	return static_cast<long double>(v);
}

static inline long double DiffUHugeintToLongDouble(uhugeint_t x, uhugeint_t anchor) {
	if (x.upper == anchor.upper && x.lower == anchor.lower) {
		return 0.0L;
	}
	bool x_ge = (x.upper > anchor.upper) || (x.upper == anchor.upper && x.lower >= anchor.lower);
	uhugeint_t hi_v = x_ge ? x : anchor;
	uhugeint_t lo_v = x_ge ? anchor : x;
	uint64_t lo = hi_v.lower - lo_v.lower;
	uint64_t borrow = hi_v.lower < lo_v.lower ? 1ULL : 0ULL;
	uint64_t hi = hi_v.upper - lo_v.upper - borrow;
	long double mag = StatsInputToLongDouble(uhugeint_t(hi, lo));
	return x_ge ? mag : -mag;
}

static inline long double DiffHugeintToLongDouble(hugeint_t x, hugeint_t anchor) {
	if (x.upper == anchor.upper && x.lower == anchor.lower) {
		return 0.0L;
	}
	bool x_ge = (x.upper > anchor.upper) || (x.upper == anchor.upper && x.lower >= anchor.lower);
	hugeint_t hi_v = x_ge ? x : anchor;
	hugeint_t lo_v = x_ge ? anchor : x;
	uint64_t lo = hi_v.lower - lo_v.lower;
	uint64_t borrow = hi_v.lower < lo_v.lower ? 1ULL : 0ULL;
	uint64_t hi = static_cast<uint64_t>(hi_v.upper) - static_cast<uint64_t>(lo_v.upper) - borrow;
	long double mag = StatsInputToLongDouble(uhugeint_t(hi, lo));
	return x_ge ? mag : -mag;
}

struct PgStatsBaseOp {
	static void Initialize(PgStatsState &state) {
		state.count = 0;
		StoreLongDouble(state.mean_bytes, 0.0L);
		StoreLongDouble(state.m2_bytes, 0.0L);
		state.anchor = uhugeint_t(0, 0);
		state.has_anchor = false;
		state.is_unsigned_anchor = false;
		state.has_nonfinite = false;
	}

	template <class INPUT_TYPE>
	static inline long double ValueInStateFrame(PgStatsState &state, const INPUT_TYPE &input) {
		if constexpr (std::is_same_v<INPUT_TYPE, hugeint_t>) {
			if (!state.has_anchor) {
				state.anchor = uhugeint_t(static_cast<uint64_t>(input.upper), input.lower);
				state.has_anchor = true;
				state.is_unsigned_anchor = false;
			}
			hugeint_t a(static_cast<int64_t>(state.anchor.upper), state.anchor.lower);
			return DiffHugeintToLongDouble(input, a);
		} else if constexpr (std::is_same_v<INPUT_TYPE, uhugeint_t>) {
			if (!state.has_anchor) {
				state.anchor = input;
				state.has_anchor = true;
				state.is_unsigned_anchor = true;
			}
			return DiffUHugeintToLongDouble(input, state.anchor);
		} else {
			return StatsInputToLongDouble(input);
		}
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void Operation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &) {
		long double x = ValueInStateFrame(state, input);
		if (!std::isfinite(x)) {
			state.has_nonfinite = true;
		}
		state.count += 1ULL;
		long double mean = LoadLongDouble(state.mean_bytes);
		long double delta = x - mean;
		long double new_mean = mean + delta / static_cast<long double>(state.count);
		long double delta2 = x - new_mean;
		StoreLongDouble(state.mean_bytes, new_mean);
		StoreLongDouble(state.m2_bytes, LoadLongDouble(state.m2_bytes) + delta * delta2);
	}

	static void CombineStates(const PgStatsState &source, PgStatsState &target) {
		if (source.count == 0) {
			return;
		}
		if (target.count == 0) {
			target = source;
			return;
		}
		uint64_t total = target.count + source.count;
		long double tc = static_cast<long double>(target.count);
		long double sc = static_cast<long double>(source.count);
		long double tot = static_cast<long double>(total);
		long double s_mean = LoadLongDouble(source.mean_bytes);
		if (target.has_anchor && source.has_anchor &&
		    (target.anchor.upper != source.anchor.upper || target.anchor.lower != source.anchor.lower)) {
			if (target.is_unsigned_anchor) {
				s_mean += DiffUHugeintToLongDouble(source.anchor, target.anchor);
			} else {
				hugeint_t sa(static_cast<int64_t>(source.anchor.upper), source.anchor.lower);
				hugeint_t ta(static_cast<int64_t>(target.anchor.upper), target.anchor.lower);
				s_mean += DiffHugeintToLongDouble(sa, ta);
			}
		}
		long double t_mean = LoadLongDouble(target.mean_bytes);
		long double delta = s_mean - t_mean;
		StoreLongDouble(target.mean_bytes, t_mean + delta * (sc / tot));
		StoreLongDouble(target.m2_bytes, LoadLongDouble(source.m2_bytes) + LoadLongDouble(target.m2_bytes) +
		                                     delta * delta * (tc * sc / tot));
		target.count = total;
		target.has_nonfinite = target.has_nonfinite || source.has_nonfinite;
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void ConstantOperation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &, idx_t count) {
		if (count == 0) {
			return;
		}
		PgStatsState batch;
		Initialize(batch);
		batch.count = static_cast<uint64_t>(count);
		long double x = ValueInStateFrame(batch, input);
		batch.has_nonfinite = !std::isfinite(x);
		StoreLongDouble(batch.mean_bytes, x);
		StoreLongDouble(batch.m2_bytes, batch.has_nonfinite ? std::numeric_limits<long double>::quiet_NaN() : 0.0L);
		CombineStates(batch, state);
	}

	template <class STATE, class OP>
	static void Combine(const STATE &source, STATE &target, AggregateInputData &) {
		CombineStates(source, target);
	}

	static bool IgnoreNull() {
		return true;
	}
};

struct PgStatsDecimalBindData : public FunctionData {
	uint8_t out_w = 38;
	uint8_t in_s = 0;
	uint8_t out_s = 16;

	PgStatsDecimalBindData(uint8_t out_w_p, uint8_t in_s_p, uint8_t out_s_p)
	    : out_w(out_w_p), in_s(in_s_p), out_s(out_s_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<PgStatsDecimalBindData>(out_w, in_s, out_s);
	}

	bool Equals(const FunctionData &other) const override {
		auto &o = other.Cast<PgStatsDecimalBindData>();
		return out_w == o.out_w && in_s == o.in_s && out_s == o.out_s;
	}
};

static void ComputePgStatsDims(int int_digits, int in_s, bool is_variance, uint8_t &out_w, uint8_t &out_s) {
	int eff_int = is_variance ? std::min(38, 2 * int_digits + 1) : std::min(38, int_digits + 1);
	int desired_s = std::max(16, in_s);
	int avail_s = std::max(0, 38 - eff_int);
	int kept_s = avail_s;
	if (is_variance) {
		int min_var_s = std::min(10, std::max(0, 38 - int_digits));
		kept_s = std::max(avail_s, min_var_s);
	}
	out_s = static_cast<uint8_t>(std::min(desired_s, kept_s));
	out_w = static_cast<uint8_t>(std::max(19, std::min(38, eff_int + static_cast<int>(out_s))));
}

static long double Pow10LD(int exp) {
	if (exp == 0) {
		return 1.0L;
	}
	long double base = 1.0L;
	int abs_exp = exp < 0 ? -exp : exp;
	for (int i = 0; i < abs_exp; i++) {
		base *= 10.0L;
	}
	return exp > 0 ? base : (1.0L / base);
}

static hugeint_t LongDoubleToNonNegDecimalHugeint(long double val, uint8_t out_w) {
	if (!std::isfinite(val)) {
		throw OutOfRangeException("numeric field overflow");
	}
	if (val < 0.0L) {
		val = 0.0L;
	}
	long double rounded = std::floor(val + 0.5L);
	if (!std::isfinite(rounded) || rounded >= 1e39L) {
		throw OutOfRangeException("numeric field overflow");
	}
	constexpr long double two64 = 18446744073709551616.0L;
	long double q_hi = std::floor(rounded / two64);
	long double rem = rounded - q_hi * two64;
	if (rem < 0.0L) {
		q_hi -= 1.0L;
		rem += two64;
	} else if (rem >= two64) {
		q_hi += 1.0L;
		rem -= two64;
	}
	if (q_hi < 0.0L || q_hi >= two64) {
		throw OutOfRangeException("numeric field overflow");
	}
	uhugeint_t u(static_cast<uint64_t>(q_hi), static_cast<uint64_t>(rem));
	if (U256::FromUHugeint(u) > MaxDecimalForWidth(out_w)) {
		throw OutOfRangeException("numeric field overflow");
	}
	return SignedFromUHugeint(u, false);
}

template <bool IS_VARIANCE, bool IS_SAMPLE>
struct PgDecimalStatsOp : public PgStatsBaseOp {
	template <class RESULT_TYPE, class STATE>
	static void Finalize(STATE &state, RESULT_TYPE &target, AggregateFinalizeData &finalize_data) {
		if (IS_SAMPLE) {
			if (state.count <= 1) {
				finalize_data.ReturnNull();
				return;
			}
		} else {
			if (state.count == 0) {
				finalize_data.ReturnNull();
				return;
			}
			if (state.count == 1) {
				target = hugeint_t(0);
				return;
			}
		}
		auto &bind_data = finalize_data.input.bind_data->Cast<PgStatsDecimalBindData>();
		long double denom = static_cast<long double>(IS_SAMPLE ? (state.count - 1ULL) : state.count);
		long double raw_m2 = LoadLongDouble(state.m2_bytes);
		long double m2 = raw_m2 < 0.0L ? 0.0L : raw_m2;
		long double raw = m2 / denom;
		long double res = IS_VARIANCE ? (raw * Pow10LD(static_cast<int>(bind_data.out_s) - 2 * static_cast<int>(bind_data.in_s)))
		                              : (std::sqrt(raw) * Pow10LD(static_cast<int>(bind_data.out_s) - static_cast<int>(bind_data.in_s)));
		target = LongDoubleToNonNegDecimalHugeint(res, bind_data.out_w);
	}
};

template <bool IS_VARIANCE, bool IS_SAMPLE>
struct PgDoubleStatsOp : public PgStatsBaseOp {
	template <class RESULT_TYPE, class STATE>
	static void Finalize(STATE &state, RESULT_TYPE &target, AggregateFinalizeData &finalize_data) {
		if (IS_SAMPLE) {
			if (state.count <= 1) {
				finalize_data.ReturnNull();
				return;
			}
		} else {
			if (state.count == 0) {
				finalize_data.ReturnNull();
				return;
			}
			if (state.count == 1) {
				if (state.has_nonfinite) {
					target = std::numeric_limits<double>::quiet_NaN();
				} else {
					target = 0.0;
				}
				return;
			}
		}
		if (state.has_nonfinite) {
			target = std::numeric_limits<double>::quiet_NaN();
			return;
		}
		long double denom = static_cast<long double>(IS_SAMPLE ? (state.count - 1ULL) : state.count);
		long double raw_m2 = LoadLongDouble(state.m2_bytes);
		long double m2 = raw_m2 < 0.0L ? 0.0L : raw_m2;
		long double raw = m2 / denom;
		double res = static_cast<double>(IS_VARIANCE ? raw : std::sqrt(raw));
		if (std::isnan(res)) {
			res = std::numeric_limits<double>::quiet_NaN();
		} else if (!std::isfinite(res)) {
			throw OutOfRangeException("value out of range: overflow");
		}
		target = res;
	}
};

template <int INT_DIGITS, bool IS_VARIANCE, bool IS_SAMPLE>
static unique_ptr<FunctionData> BindPgIntStats(BindAggregateFunctionInput &input) {
	auto &bound_fn = input.GetBoundFunction();
	uint8_t out_w = 38;
	uint8_t out_s = 16;
	ComputePgStatsDims(INT_DIGITS, 0, IS_VARIANCE, out_w, out_s);
	bound_fn.SetReturnType(LogicalType::DECIMAL(out_w, out_s));
	return make_uniq<PgStatsDecimalBindData>(out_w, 0, out_s);
}

template <class INPUT_TYPE, int INT_DIGITS, bool IS_VARIANCE, bool IS_SAMPLE>
static AggregateFunction MakePgIntStatsAggregate(const LogicalType &arg_type) {
	uint8_t out_w = 38;
	uint8_t out_s = 16;
	ComputePgStatsDims(INT_DIGITS, 0, IS_VARIANCE, out_w, out_s);
	auto ret_type = LogicalType::DECIMAL(out_w, out_s);
	auto fn = AggregateFunction::UnaryAggregate<PgStatsState, INPUT_TYPE, hugeint_t,
	                                            PgDecimalStatsOp<IS_VARIANCE, IS_SAMPLE>>(arg_type, ret_type);
	fn.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	fn.SetBindCallback(BindPgIntStats<INT_DIGITS, IS_VARIANCE, IS_SAMPLE>);
	return fn;
}

template <bool IS_VARIANCE, bool IS_SAMPLE>
static unique_ptr<FunctionData> BindPgDecimalStats(BindAggregateFunctionInput &input) {
	auto &function = input.GetBoundFunction();
	auto &arguments = input.GetArguments();
	uint8_t w = 1, s = 0;
	ExtractDecimalDims(arguments[0]->GetReturnType(), w, s);
	int int_digits = std::max(0, static_cast<int>(w) - static_cast<int>(s));
	uint8_t out_w = 38, out_s = s;
	ComputePgStatsDims(int_digits, s, IS_VARIANCE, out_w, out_s);
	auto in_type = LogicalType::DECIMAL(38, s);
	auto ret_type = LogicalType::DECIMAL(out_w, out_s);
	auto impl = AggregateFunction::UnaryAggregate<PgStatsState, hugeint_t, hugeint_t,
	                                              PgDecimalStatsOp<IS_VARIANCE, IS_SAMPLE>>(in_type, ret_type);
	impl.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	auto orig_name = function.GetName();
	function.ReplaceImplementation(impl);
	function.SetName(std::move(orig_name));
	function.GetArguments()[0] = in_type;
	function.SetReturnType(ret_type);
	return make_uniq<PgStatsDecimalBindData>(out_w, s, out_s);
}

template <bool IS_VARIANCE, bool IS_SAMPLE>
static AggregateFunctionSet BuildPgStatsAggregateSet(const string &name) {
	AggregateFunctionSet set {Identifier(name)};
	set.AddFunction(MakePgIntStatsAggregate<int8_t, 3, IS_VARIANCE, IS_SAMPLE>(LogicalType::TINYINT));
	set.AddFunction(MakePgIntStatsAggregate<uint8_t, 3, IS_VARIANCE, IS_SAMPLE>(LogicalType::UTINYINT));
	set.AddFunction(MakePgIntStatsAggregate<int16_t, 5, IS_VARIANCE, IS_SAMPLE>(LogicalType::SMALLINT));
	set.AddFunction(MakePgIntStatsAggregate<uint16_t, 5, IS_VARIANCE, IS_SAMPLE>(LogicalType::USMALLINT));
	set.AddFunction(MakePgIntStatsAggregate<int32_t, 10, IS_VARIANCE, IS_SAMPLE>(LogicalType::INTEGER));
	set.AddFunction(MakePgIntStatsAggregate<uint32_t, 10, IS_VARIANCE, IS_SAMPLE>(LogicalType::UINTEGER));
	set.AddFunction(MakePgIntStatsAggregate<int64_t, 19, IS_VARIANCE, IS_SAMPLE>(LogicalType::BIGINT));
	set.AddFunction(MakePgIntStatsAggregate<uint64_t, 20, IS_VARIANCE, IS_SAMPLE>(LogicalType::UBIGINT));
	set.AddFunction(MakePgIntStatsAggregate<hugeint_t, 38, IS_VARIANCE, IS_SAMPLE>(LogicalType::HUGEINT));
	set.AddFunction(MakePgIntStatsAggregate<uhugeint_t, 38, IS_VARIANCE, IS_SAMPLE>(LogicalType::UHUGEINT));

	AggregateFunction dec_fn({LogicalTypeId::DECIMAL}, LogicalTypeId::DECIMAL, nullptr, nullptr, nullptr, nullptr,
	                         nullptr, FunctionNullHandling::DEFAULT_NULL_HANDLING, nullptr,
	                         BindPgDecimalStats<IS_VARIANCE, IS_SAMPLE>);
	dec_fn.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	set.AddFunction(std::move(dec_fn));

	auto flt_fn = AggregateFunction::UnaryAggregate<PgStatsState, float, double, PgDoubleStatsOp<IS_VARIANCE, IS_SAMPLE>>(
	    LogicalType::FLOAT, LogicalType::DOUBLE);
	flt_fn.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	set.AddFunction(std::move(flt_fn));

	auto dbl_fn =
	    AggregateFunction::UnaryAggregate<PgStatsState, double, double, PgDoubleStatsOp<IS_VARIANCE, IS_SAMPLE>>(
	        LogicalType::DOUBLE, LogicalType::DOUBLE);
	dbl_fn.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	set.AddFunction(std::move(dbl_fn));

	return set;
}

static void RegisterPgCompatAggregates(ExtensionLoader &loader) {
	AggregateFunctionSet pg_sum("pg_sum");
	auto add_sum = [&](AggregateFunction fn) {
		fn.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
		pg_sum.AddFunction(std::move(fn));
	};
	add_sum(AggregateFunction::UnaryAggregate<PgExactSumState, int8_t, int64_t, PgSumToBigintOp>(LogicalType::TINYINT,
	                                                                                             LogicalType::BIGINT));
	add_sum(AggregateFunction::UnaryAggregate<PgExactSumState, uint8_t, int64_t, PgSumToBigintOp>(LogicalType::UTINYINT,
	                                                                                              LogicalType::BIGINT));
	add_sum(AggregateFunction::UnaryAggregate<PgExactSumState, int16_t, int64_t, PgSumToBigintOp>(
	    LogicalType::SMALLINT, LogicalType::BIGINT));
	add_sum(AggregateFunction::UnaryAggregate<PgExactSumState, uint16_t, int64_t, PgSumToBigintOp>(
	    LogicalType::USMALLINT, LogicalType::BIGINT));
	add_sum(AggregateFunction::UnaryAggregate<PgExactSumState, int32_t, int64_t, PgSumToBigintOp>(
	    LogicalType::INTEGER, LogicalType::BIGINT));
	add_sum(AggregateFunction::UnaryAggregate<PgExactSumState, uint32_t, int64_t, PgSumToBigintOp>(
	    LogicalType::UINTEGER, LogicalType::BIGINT));
	auto dec38_0 = LogicalType::DECIMAL(38, 0);
	add_sum(AggregateFunction::UnaryAggregate<PgExactSumState, int64_t, hugeint_t, PgSumToDecimalOp>(
	    LogicalType::BIGINT, dec38_0));
	add_sum(AggregateFunction::UnaryAggregate<PgExactSumState, uint64_t, hugeint_t, PgSumToDecimalOp>(
	    LogicalType::UBIGINT, dec38_0));
	add_sum(AggregateFunction::UnaryAggregate<PgExactSumState, hugeint_t, hugeint_t, PgSumToDecimalOp>(
	    LogicalType::HUGEINT, dec38_0));
	add_sum(AggregateFunction::UnaryAggregate<PgExactSumState, uhugeint_t, hugeint_t, PgSumToDecimalOp>(
	    LogicalType::UHUGEINT, dec38_0));
	add_sum(AggregateFunction({LogicalTypeId::DECIMAL}, LogicalTypeId::DECIMAL, nullptr, nullptr, nullptr, nullptr,
	                          nullptr, FunctionNullHandling::DEFAULT_NULL_HANDLING, nullptr, BindPgDecimalSum));
	add_sum(AggregateFunction::UnaryAggregate<PgFloatSumState<float>, float, float, PgFloatSumOp>(
	    LogicalType::FLOAT, LogicalType::FLOAT));
	add_sum(AggregateFunction::UnaryAggregate<PgFloatSumState<double>, double, double, PgFloatSumOp>(
	    LogicalType::DOUBLE, LogicalType::DOUBLE));
	add_sum(AggregateFunction::UnaryAggregate<PgIntervalSumState, interval_t, interval_t, PgIntervalSumOp>(
	    LogicalType::INTERVAL, LogicalType::INTERVAL));
	loader.RegisterFunction(std::move(pg_sum));

	AggregateFunctionSet pg_avg("pg_avg");
	pg_avg.AddFunction(MakePgIntAvgAggregate<int8_t, 3>(LogicalType::TINYINT));
	pg_avg.AddFunction(MakePgIntAvgAggregate<uint8_t, 3>(LogicalType::UTINYINT));
	pg_avg.AddFunction(MakePgIntAvgAggregate<int16_t, 5>(LogicalType::SMALLINT));
	pg_avg.AddFunction(MakePgIntAvgAggregate<uint16_t, 5>(LogicalType::USMALLINT));
	pg_avg.AddFunction(MakePgIntAvgAggregate<int32_t, 10>(LogicalType::INTEGER));
	pg_avg.AddFunction(MakePgIntAvgAggregate<uint32_t, 10>(LogicalType::UINTEGER));
	pg_avg.AddFunction(MakePgIntAvgAggregate<int64_t, 19>(LogicalType::BIGINT));
	pg_avg.AddFunction(MakePgIntAvgAggregate<uint64_t, 20>(LogicalType::UBIGINT));
	pg_avg.AddFunction(MakePgIntAvgAggregate<hugeint_t, 38>(LogicalType::HUGEINT));
	pg_avg.AddFunction(MakePgIntAvgAggregate<uhugeint_t, 38>(LogicalType::UHUGEINT));
	AggregateFunction dec_avg({LogicalTypeId::DECIMAL}, LogicalTypeId::DECIMAL, nullptr, nullptr, nullptr, nullptr,
	                          nullptr, FunctionNullHandling::DEFAULT_NULL_HANDLING, nullptr, BindPgDecimalAvg);
	dec_avg.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	pg_avg.AddFunction(std::move(dec_avg));
	auto flt_avg = AggregateFunction::UnaryAggregate<PgDoubleAvgState, float, double, PgDoubleAvgOp>(
	    LogicalType::FLOAT, LogicalType::DOUBLE);
	flt_avg.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	pg_avg.AddFunction(std::move(flt_avg));
	auto dbl_avg = AggregateFunction::UnaryAggregate<PgDoubleAvgState, double, double, PgDoubleAvgOp>(
	    LogicalType::DOUBLE, LogicalType::DOUBLE);
	dbl_avg.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	pg_avg.AddFunction(std::move(dbl_avg));
	auto iv_avg = AggregateFunction::UnaryAggregate<PgIntervalAvgState, interval_t, interval_t, PgIntervalAvgOp>(
	    LogicalType::INTERVAL, LogicalType::INTERVAL);
	iv_avg.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	pg_avg.AddFunction(std::move(iv_avg));
	loader.RegisterFunction(std::move(pg_avg));

	loader.RegisterFunction(BuildPgStatsAggregateSet<false, true>("pg_stddev_samp"));
	loader.RegisterFunction(BuildPgStatsAggregateSet<false, false>("pg_stddev_pop"));
	loader.RegisterFunction(BuildPgStatsAggregateSet<true, true>("pg_var_samp"));
	loader.RegisterFunction(BuildPgStatsAggregateSet<true, false>("pg_var_pop"));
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
	auto dec_div = MakeFallibleBinary({LogicalTypeId::DECIMAL, LogicalTypeId::DECIMAL}, LogicalTypeId::DECIMAL,
	                                  nullptr, BindPgDecimalDivide);
	dec_div.SetResolveTypesCallback(ResolvePgDecimalDivideTypes);
	pg_div.AddFunction(std::move(dec_div));
	pg_div.AddFunction(
	    MakeFallibleBinary({LogicalType::INTERVAL, LogicalType::DOUBLE}, LogicalType::INTERVAL, PgIntervalDivFun));
	loader.RegisterFunction(std::move(pg_div));

	ScalarFunctionSet pg_mul("pg_mul");
	pg_mul.AddFunction(
	    MakeFallibleBinary({LogicalType::TINYINT, LogicalType::TINYINT}, LogicalType::TINYINT, PgIntMulFun<int8_t>));
	pg_mul.AddFunction(
	    MakeFallibleBinary({LogicalType::SMALLINT, LogicalType::SMALLINT}, LogicalType::SMALLINT, PgIntMulFun<int16_t>));
	pg_mul.AddFunction(
	    MakeFallibleBinary({LogicalType::INTEGER, LogicalType::INTEGER}, LogicalType::INTEGER, PgIntMulFun<int32_t>));
	pg_mul.AddFunction(
	    MakeFallibleBinary({LogicalType::BIGINT, LogicalType::BIGINT}, LogicalType::BIGINT, PgIntMulFun<int64_t>));
	pg_mul.AddFunction(
	    MakeFallibleBinary({LogicalType::HUGEINT, LogicalType::HUGEINT}, LogicalType::HUGEINT, PgIntMulFun<hugeint_t>));
	pg_mul.AddFunction(
	    MakeFallibleBinary({LogicalType::UTINYINT, LogicalType::UTINYINT}, LogicalType::UTINYINT, PgIntMulFun<uint8_t>));
	pg_mul.AddFunction(MakeFallibleBinary({LogicalType::USMALLINT, LogicalType::USMALLINT}, LogicalType::USMALLINT,
	                                      PgIntMulFun<uint16_t>));
	pg_mul.AddFunction(MakeFallibleBinary({LogicalType::UINTEGER, LogicalType::UINTEGER}, LogicalType::UINTEGER,
	                                      PgIntMulFun<uint32_t>));
	pg_mul.AddFunction(
	    MakeFallibleBinary({LogicalType::UBIGINT, LogicalType::UBIGINT}, LogicalType::UBIGINT, PgIntMulFun<uint64_t>));
	pg_mul.AddFunction(MakeFallibleBinary({LogicalType::UHUGEINT, LogicalType::UHUGEINT}, LogicalType::UHUGEINT,
	                                      PgIntMulFun<uhugeint_t>));
	pg_mul.AddFunction(
	    MakeFallibleBinary({LogicalType::FLOAT, LogicalType::FLOAT}, LogicalType::FLOAT, PgFloatMulFun<float>));
	pg_mul.AddFunction(
	    MakeFallibleBinary({LogicalType::DOUBLE, LogicalType::DOUBLE}, LogicalType::DOUBLE, PgFloatMulFun<double>));
	auto dec_mul = MakeFallibleBinary({LogicalTypeId::DECIMAL, LogicalTypeId::DECIMAL}, LogicalTypeId::DECIMAL,
	                                  nullptr, BindPgDecimalMultiply);
	dec_mul.SetResolveTypesCallback(ResolvePgDecimalMultiplyTypes);
	pg_mul.AddFunction(std::move(dec_mul));
	pg_mul.AddFunction(
	    MakeFallibleBinary({LogicalType::INTERVAL, LogicalType::BIGINT}, LogicalType::INTERVAL, PgIntervalIntMulFun));
	pg_mul.AddFunction(
	    MakeFallibleBinary({LogicalType::BIGINT, LogicalType::INTERVAL}, LogicalType::INTERVAL, PgIntIntervalMulFun));
	pg_mul.AddFunction(
	    MakeFallibleBinary({LogicalType::INTERVAL, LogicalType::DOUBLE}, LogicalType::INTERVAL, PgIntervalDoubleMulFun));
	pg_mul.AddFunction(
	    MakeFallibleBinary({LogicalType::DOUBLE, LogicalType::INTERVAL}, LogicalType::INTERVAL, PgDoubleIntervalMulFun));
	loader.RegisterFunction(std::move(pg_mul));

	ScalarFunctionSet pg_round("pg_round");
	auto add_round = [&](LogicalType t, scalar_function_t fn, bind_scalar_function_t bind = nullptr,
	                     bool fallible = false, resolve_scalar_types_t resolve = nullptr) {
		ScalarFunction fun({t}, t, std::move(fn), bind);
		fun.SetStability(FunctionStability::CONSISTENT);
		if (fallible) {
			fun.SetFallible();
		}
		if (resolve) {
			fun.SetResolveTypesCallback(resolve);
		}
		pg_round.AddFunction(std::move(fun));
	};
	add_round(LogicalType::DOUBLE, PgRoundDoubleFun);
	add_round(LogicalType::FLOAT, PgRoundFloatFun);
	add_round(LogicalTypeId::DECIMAL, nullptr, BindPgDecimalRound, true, ResolvePgDecimalRoundTypes);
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

	RegisterPgCompatAggregates(loader);
}

} // namespace duckdb
