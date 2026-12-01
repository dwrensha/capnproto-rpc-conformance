@0xac117d50111bea4d;

interface Node {
  branch @0 (digit :UInt8) -> (child :Node);
  read @1 () -> (value :UInt32);
}
