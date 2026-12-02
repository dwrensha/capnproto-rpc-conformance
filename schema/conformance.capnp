@0xac117d50111bea4d;

interface Node {
  branch @0 (digit :UInt8) -> (child :Node);
  read @1 () -> (value :UInt32);
  next @2 () -> (value :UInt32);
  echo @3 (node :Node) -> (node :Node);
  invoke @4 (node :Node) -> (value :UInt32);
  begin @5 () -> (pending :Node, destination :Node);
  advance @6 (stage :Stage) -> ();
  write @7 (amount :UInt32, gate :Node) -> stream;
  total @8 () -> (value :UInt32);

  enum Stage { chain @0; fulfill @1; reject @2; }
}
