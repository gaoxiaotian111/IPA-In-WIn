// Compiled for iPhone ARM64. The host must execute this machine code unchanged.
@_cdecl("ProbeSwiftArithmetic")
@inline(never)
public func probeSwiftArithmetic(_ a: Int64, _ b: Int64) -> Int64 {
    return (a &* 3) &+ b
}

// A dynamic loop checks more than one optimized arithmetic instruction.
@_cdecl("ProbeSwiftFold")
@inline(never)
public func probeSwiftFold(_ count: UInt64, _ seed: UInt64) -> UInt64 {
    var value = seed
    var index: UInt64 = 0
    while index < count {
        value = (value &* 1_664_525) &+ 1_013_904_223
        index &+= 1
    }
    return value
}
