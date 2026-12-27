#include <gtest/gtest.h>

#include "gemini_alloc.h"
#include "json_value.h"

TEST(JsonBoxingTest, CopyKeepsSourceAndCapacity) {
  for (bool integers : {true, false}) {
    auto* source = JsonValue::CreateArray();
    ASSERT_TRUE(source->ArrayReserve(8));
    ASSERT_TRUE(integers ? source->ArrayAppendInt(42) : source->ArrayAppendDouble(1.5));
    auto* copy = source->CloneBoxedNumbers();
    ASSERT_NE(copy, nullptr);
    EXPECT_FALSE(copy->IsTypedArray());
    EXPECT_EQ(copy->ArrayCap(), source->ArrayCap());
    EXPECT_TRUE(copy->DeepEqual(source));
    EXPECT_EQ(copy->CloneBoxedNumbers(), nullptr);
    ASSERT_TRUE(copy->ArrayReplace(0, JsonValue::CreateInteger(7)));
    EXPECT_TRUE(source->IsTypedArray());
    EXPECT_FALSE(copy->DeepEqual(source));
    JsonValue::Destroy(copy);
    JsonValue::Destroy(source);
  }
}

TEST(JsonBoxingTest, AllocationFailureLeavesTypedSourceIntact) {
  const int64_t data[] = {4, 1234567, 5};
  auto* source = JsonValue::CreateIntArrayFrom(data, 3);
  ASSERT_NE(source, nullptr);
  const auto* original = source->IntArrayData();

  // Allow the array node, its header and pointer slots, and one boxed integer.
  AllocationBudget budget;
  budget.remaining = sizeof(JsonValue) * 2 + sizeof(uint32_t) * 2 + sizeof(JsonValue*) * 3;
  auto* previous = AllocationBudget::active;
  AllocationBudget::active = &budget;
  auto* copy = source->CloneBoxedNumbers();
  AllocationBudget::active = previous;

  EXPECT_TRUE(budget.rejected);
  EXPECT_EQ(copy, nullptr);
  EXPECT_TRUE(source->IsIntArray());
  EXPECT_EQ(source->IntArrayData(), original);
  EXPECT_EQ(source->ArrayLen(), 3u);
  EXPECT_EQ(source->IntArrayData()[1], data[1]);
  JsonValue::Destroy(copy);
  JsonValue::Destroy(source);
}
