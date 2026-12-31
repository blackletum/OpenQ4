// The bloom pyramid's targets may hold 6 mantissa bits for red and green and 5
// for blue. Vulkan lets a device cut the rest off, which darkens and yellows a
// wide glow a little in every pass, so round to what the target can hold.
vec3 BloomStored( vec3 color, float packedTarget ) {
	if ( packedTarget < 0.5 ) {
		return color;
	}
	uvec3 bits = floatBitsToUint( min( color, vec3( 64512.0 ) ) );
	return uintBitsToFloat( ( bits + uvec3( 0x10000u, 0x10000u, 0x20000u ) )
		& uvec3( 0xFFFE0000u, 0xFFFE0000u, 0xFFFC0000u ) );
}
