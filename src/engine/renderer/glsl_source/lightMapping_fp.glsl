/*
===========================================================================
Copyright (C) 2006-2011 Robert Beckebans <trebor_7@users.sourceforge.net>

This file is part of XreaL source code.

XreaL source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

XreaL source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with XreaL source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/

/* lightMapping_fp.glsl */

#insert common
#insert computeLight_fp
#insert reliefMapping_fp

#define LIGHTMAPPING_GLSL
#define LIGHTGRID_GLSL

uniform sampler2D	u_DiffuseMap;
uniform sampler2D	u_MaterialMap;
uniform sampler2D	u_GlowMap;

uniform float		u_AlphaThreshold;
uniform vec3		u_ViewOrigin;

uniform colorModulatePack u_ColorModulateColorGen;

IN(smooth) vec3		var_Position;
IN(smooth) vec2		var_TexCoords;
IN(smooth) vec4		var_Color;
IN(smooth) vec3		var_Tangent;
IN(smooth) vec3		var_Binormal;
IN(smooth) vec3		var_Normal;

uniform sampler2D u_LightMap;
uniform sampler3D u_LightGrid1;

uniform sampler2D u_DeluxeMap;
uniform sampler3D u_LightGrid2;

#if defined(USE_LIGHT_MAPPING) || defined(USE_DELUXE_MAPPING)
	IN(smooth) vec2 var_TexLight;
#endif

#if defined(USE_GRID_LIGHTING) || defined(USE_GRID_DELUXE_MAPPING)
	uniform vec3 u_LightGridOrigin;
	uniform vec3 u_LightGridScale;
#endif

#if defined(USE_MATERIAL_SYSTEM)
	uniform bool u_ShowTris;
	uniform vec3 u_MaterialColour;
#endif

#if defined(r_sunShadows) && defined(USE_LIGHT_MAPPING) && defined(USE_BSP_SURFACE) && !defined(USE_MATERIAL_SYSTEM)
	#define USE_SUN_SHADOWS
	uniform sampler2DShadow u_SunShadowMap;
	uniform mat4 u_SunShadowMatrix;
	// strength, light map brightness where shadows begin and are full, size of a texel
	uniform vec4 u_SunShadowParams;
	uniform vec3 u_SunDirection;

	float SunShadowTap( vec3 coords )
	{
		#if __VERSION__ >= 130
			return texture( u_SunShadowMap, coords );
		#else
			return shadow2D( u_SunShadowMap, coords ).r;
		#endif
	}

	// How much of the static light is left where a model stands between the surface and the sun.
	float SunShadow( vec3 position, vec3 normal, vec3 staticLight )
	{
		vec3 coords = ( u_SunShadowMatrix * vec4( position, 1.0 ) ).xyz;

		// the shadows end softly at the border of the map
		vec2 border = 1.0 - smoothstep( 0.42, 0.5, abs( coords.xy - 0.5 ) );

		/* The light map has the shadows of the level itself: nothing takes the light of the sun away
		where it does not come, neither there nor on a side that faces away from it. */
		float sunlit = dot( staticLight, vec3( 0.2126, 0.7152, 0.0722 ) );
		sunlit = smoothstep( u_SunShadowParams.y, u_SunShadowParams.z, sunlit );
		sunlit *= smoothstep( 0.0, 0.15, dot( normal, u_SunDirection ) );

		float amount = u_SunShadowParams.x * sunlit * border.x * border.y;

		if ( amount <= 0.0 )
		{
			return 1.0;
		}

		float texel = 1.25 * u_SunShadowParams.w;
		float light = 0.0;
		for ( int y = -1; y <= 1; y++ )
		{
			for ( int x = -1; x <= 1; x++ )
			{
				light += SunShadowTap( coords + vec3( vec2( x, y ) * texel, 0.0 ) );
			}
		}

		return 1.0 - amount * ( 1.0 - light / 9.0 );
	}
#endif

#insert shaderProfiler_fp

DECLARE_OUTPUT(vec4)

void main()
{
	#insert material_fp

	#if defined(USE_MATERIAL_SYSTEM)
		if( u_ShowTris ) {
			outputColor = vec4( 0.0, 0.0, 1.0, 1.0 );
			return;
		}
	#endif

	// Compute view direction in world space.
	vec3 viewDir = normalize(u_ViewOrigin - var_Position);

	vec2 texCoords = var_TexCoords;

	vec3 surfaceNormal = var_Normal.xyz;

	#if defined(USE_DELUXE_MAPPING)
		// Compute light direction in world space from deluxe map.
		vec4 deluxe = texture2D(u_DeluxeMap, var_TexLight);
		vec3 lightDir = normalize(2.0 * deluxe.xyz - 1.0);

		/* q3map2 stores the direction of the light on the side of the surface
		that it lit. A normal that points away from that light is the back of a
		two-sided surface, such as a fence with cull none, or a patch whose
		normals the renderer made the other way round: turn it, or the surface
		gets no static light at all. */
		if ( dot( surfaceNormal, lightDir ) < 0.0 )
		{
			surfaceNormal = -surfaceNormal;
		}
	#endif

	mat3 tangentToWorldMatrix = mat3(var_Tangent.xyz, var_Binormal.xyz, surfaceNormal);

	#if defined(USE_RELIEF_MAPPING)
		// Compute texcoords offset from heightmap.
		#if defined(USE_HEIGHTMAP_IN_NORMALMAP)
			vec2 texOffset = ReliefTexOffset(texCoords, viewDir, tangentToWorldMatrix, u_NormalMap);
		#else
			vec2 texOffset = ReliefTexOffset(texCoords, viewDir, tangentToWorldMatrix, u_HeightMap);
		#endif

		texCoords += texOffset;
	#endif

	// Compute the diffuse term.
	vec4 diffuse = texture2D(u_DiffuseMap, texCoords);

	// Apply vertex blend operation like: alphaGen vertex.
	diffuse *= var_Color;

	if(abs(diffuse.a + u_AlphaThreshold) <= 1.0)
	{
		discard;
		return;
	}

	// Compute normal in world space from normalmap.
	#if defined(r_normalMapping)
		vec3 normal = NormalInWorldSpace(texCoords, tangentToWorldMatrix, u_NormalMap);
	#else // !r_normalMapping
		vec3 normal = NormalInWorldSpace(texCoords, tangentToWorldMatrix);
	#endif // !r_normalMapping

	#if defined(r_specularMapping) || defined(r_physicalMapping)
		// Compute the material term.
		vec4 material = texture2D(u_MaterialMap, texCoords);
	#elif defined(r_realtimeLighting) \
		|| defined( USE_DELUXE_MAPPING ) || defined(USE_GRID_DELUXE_MAPPING )
		// The computeDynamicLights function requires this variable to exist.
		vec4 material = vec4( 0.0, 0.0, 0.0, 1.0 );
	#endif

	// Compute final color.
	vec4 color;
	color.a = diffuse.a;

	float lightFactor = ColorModulateToLightFactor( u_ColorModulateColorGen );
	#if defined(USE_LIGHT_MAPPING)
		// Compute light color from world space lightmap.
		// When doing vertex lighting with full-range overbright, this reads out
		// 1<<overbrightBits and serves for the overbright shift for vertex colors.
		vec3 lightColor = texture2D(u_LightMap, var_TexLight).rgb;
		#if defined(USE_SUN_SHADOWS)
			if ( u_SunShadowParams.x > 0.0 )
			{
				lightColor *= SunShadow( var_Position, normalize( surfaceNormal ), lightColor );
			}
		#endif

		lightColor *= lightFactor;

		color.rgb = vec3(0.0);
	#else
		// Compute light color from lightgrid.
		vec3 lightGridPos = (var_Position - u_LightGridOrigin) * u_LightGridScale;
		vec4 texel1 = texture3D(u_LightGrid1, lightGridPos);
		#if defined(USE_GRID_DELUXE_MAPPING)
			vec4 texel2 = texture3D(u_LightGrid2, lightGridPos);
		#else
			vec4 texel2 = vec4(128.0 / 255.0); // zero direction vector
		#endif
		vec3 lightDir;
		vec3 ambientColor, lightColor;
		ReadLightGrid(texel1, texel2, lightFactor, lightDir, ambientColor, lightColor);

		color.rgb = ambientColor * r_AmbientScale * diffuse.rgb;
	#endif

	#if defined(USE_LIGHT_MAPPING) && defined(USE_DELUXE_MAPPING)
		/* Lightmaps generated by q3map2 don't store the raw light value, but
		they store light premultiplied with the dot product of the light
		direction and surface normal. The line is just an attempt to reverse
		that and get the original light values.

		The lightmap stores the light in this way because for the diffuse
		lighting formula the outgoing light is equal to the incoming light
		multiplied by the above dot product multiplied by the surface albedo.
		So this premultiplication means that the diffuse lighting value can
		be calculated with a single multiply operation.

		But specular lighting and/or normal mapping formulas are more complex,
		and so you need the true light value to get correct lighting.
		Obviously the data is not good enough to recover the original color
		in all cases. The lower bound was an arbitrary chose factor to
		prevent too small divisors resulting in too bright lights.

		Increasing the value should reduce these artifacts. -- gimhael
		https://github.com/DaemonEngine/Daemon/issues/299#issuecomment-606186347
		*/

		// Divide by cosine term to restore original light color.
		lightColor /= clamp(dot(normalize(surfaceNormal), lightDir), 0.3, 1.0);
	#endif

	// Blend static light.
	#if defined(USE_DELUXE_MAPPING) || defined(USE_GRID_DELUXE_MAPPING)
		#if defined(USE_REFLECTIVE_SPECULAR)
			vec4 modifiedSpecular = material * EnvironmentalSpecularFactor(viewDir, normal);
			computeDeluxeLight(lightDir, normal, viewDir, lightColor, diffuse, modifiedSpecular, color);
		#else // !USE_REFLECTIVE_SPECULAR
			computeDeluxeLight(lightDir, normal, viewDir, lightColor, diffuse, material, color);
		#endif // !USE_REFLECTIVE_SPECULAR
	#else
		computeLight(lightColor, diffuse, color);
	#endif

	// Blend dynamic lights.
	#if defined(r_realtimeLighting)
		computeDynamicLights(var_Position, normal, viewDir, diffuse, material, color, u_LightTiles);
	#endif

	// Add Rim Lighting to highlight the edges on model entities.
	#if defined(r_rimLighting) && defined(USE_MODEL_SURFACE) && defined(USE_GRID_LIGHTING)
		float rim = pow(1.0 - clamp(dot(normal, viewDir), 0.0, 1.0), r_RimExponent);
		vec3 emission = ambientColor * rim * rim * 0.2;
		color.rgb += 0.7 * emission;
	#endif

	#if defined(r_glowMapping)
		// Blend glow map.
		vec3 glow = texture2D(u_GlowMap, texCoords).rgb;

		color.rgb += glow;
	#endif
	
	SHADER_PROFILER_SET( color )

	outputColor = color;


	// Debugging.
	#if defined(r_showNormalMaps)
		// Convert normal to [0,1] color space.
		normal = normal * 0.5 + 0.5;
		outputColor = vec4(normal, 1.0);
	#elif defined(r_showMaterialMaps)
		outputColor = material;
	#elif defined(r_showLightMaps) && defined(USE_LIGHT_MAPPING)
		outputColor = texture2D(u_LightMap, var_TexLight);
	#elif defined(r_showDeluxeMaps) && defined(USE_DELUXE_MAPPING)
		outputColor = texture2D(u_DeluxeMap, var_TexLight);
	#elif defined(USE_REFLECTIVE_SPECULAR) && defined(r_showReflectionMaps)
		vec4 envColor0 = textureCube(u_EnvironmentMap0, reflect(-viewDir, normal));
		vec4 envColor1 = textureCube(u_EnvironmentMap1, reflect(-viewDir, normal));

		outputColor = vec4( mix(envColor0, envColor1, u_EnvironmentInterpolation).rgb, 1.0 );
	#elif defined(r_showVertexColors)
		/* We need to keep the texture alpha channel so impact
		marks like creep don't fully overwrite the world texture. */
		#if defined(USE_BSP_SURFACE)
			outputColor.rgb = vec3(1.0, 1.0, 1.0);
			outputColor *= var_Color;
		#else
			outputColor.rgb = vec3(0.0, 0.0, 0.0);
		#endif
	#elif defined(USE_MATERIAL_SYSTEM) && defined(r_showGlobalMaterials)
		outputColor.rgb = u_MaterialColour + lightColor.rgb * u_MaterialColour;
	#endif
}
