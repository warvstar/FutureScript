// json() writes numbers as JavaScript does: the shortest digits that read back as the same number.
test "json numbers" {
  expect json([0.1, 0.1 + 0.2, 100, -2.5, 1 / 3]) == "[0.1,0.30000000000000004,100,-2.5,0.3333333333333333]"
  expect json([1e21, 1e-7, 123456789012345680000, 5e-324, -0]) == "[1e+21,1e-7,123456789012345680000,5e-324,0]"
  expect parseJson(json(0.1)) == 0.1 && parseJson(json(1e300)) == 1e300
}
