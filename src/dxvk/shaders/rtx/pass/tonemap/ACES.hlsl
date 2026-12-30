// ACES operator by Stephen Hill, MJP, David Neubelt
// The file is received from: https://github.com/TheRealMJP/BakingLab/blob/master/BakingLab/ACES.hlsl
// SWIPAT filed under: https://nvbugspro.nvidia.com/bug/5182738

//=================================================================================================
//
//  Baking Lab
//  by MJP and David Neubelt
//  http://mynameismjp.wordpress.com/
//
//  All code licensed under the MIT license
//
//=================================================================================================

// The code in this file was originally written by Stephen Hill (@self_shadow), who deserves all
// credit for coming up with this fit and implementing it. Buy him a beer next time you see him. :)

// sRGB => XYZ => D65_2_D60 => AP1 => RRT_SAT
static const float3x3 ACESInputMat =
{
    {0.59719, 0.35458, 0.04823},
    {0.07600, 0.90834, 0.01566},
    {0.02840, 0.13383, 0.83777}
};

// ODT_SAT => XYZ => D60_2_D65 => sRGB
static const float3x3 ACESOutputMat =
{
    { 1.60475, -0.53108, -0.07367},
    {-0.10208,  1.10813, -0.00605},
    {-0.00327, -0.07276,  1.07602}
};

// BT.709 => "in" primaries (BT.2020, blue rotated 2.058° around D65, scaled outward)
// This set of custom primaries follows the general hill aces shape but does not have the blue -> purple shift the original has 
static const float3x3 CustomInputMat =
{
    {0.598980328, 0.373243580, 0.027776092},
    {0.074383002, 0.887852524, 0.037764474},
    {0.027460524, 0.147568264, 0.824971212}
};

// "out" primaries => BT.709
static const float3x3 CustomOutputMat =
{
    { 1.596487848, -0.578507554, -0.017980293},
    {-0.101197120,  1.140718293, -0.039521174},
    {-0.000004406, -0.091817626,  1.091822032}
};


// Hill's published fit subtracts a constant black offset, which pushes the darkest inputs below zero
// and clips them away. The offset fades in with a smootherstep while the numerator is below three offsets,
// so black maps to zero, the shadows stay monotonic, and the curve above that range is unchanged.
float3 RRTAndODTFit(float3 v)
{
    const float shadowOffset = 0.000090537f;
    const float3 numerator = v * (v + 0.0245786f);
    const float3 denominator = v * (0.983729f * v + 0.4329510f) + 0.238081f;

    const float3 t = saturate(numerator / (3.0f * shadowOffset));
    const float3 offsetWeight = t * t * t * (t * (6.0f * t - 15.0f) + 10.0f);
    return (numerator - shadowOffset * offsetWeight) / denominator;
}

float3 ACESFitted(float3 color)
{
    color = mul(CustomInputMat, color);

    // Apply RRT and ODT
    color = RRTAndODTFit(color);

    color = mul(CustomOutputMat, color);

    // Clamp to [0, 1]
    color = saturate(color);

    return color;
}
