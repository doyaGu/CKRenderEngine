struct Params { color: vec4f, rect: vec4f, extra: vec4f }
@group(0) @binding(0) var<uniform> p: Params;
@group(0) @binding(1) var img: texture_2d<f32>;
@group(0) @binding(2) var linearSampler: sampler;
@group(0) @binding(3) var volume: texture_3d<f32>;
struct Vertex { @builtin(position) pos:vec4f, @location(0) uv:vec2f }
@vertex fn vs(@builtin(vertex_index) i:u32)->Vertex {
    let uv=vec2f(f32((i<<1u)&2u),f32(i&2u));
    return Vertex(vec4f(uv*vec2f(2,-2)+vec2f(-1,1),0,1),uv);
}
@fragment fn present(v:Vertex)->@location(0) vec4f {
    return vec4f(textureSample(img,linearSampler,v.uv).rgb,1);
}
@fragment fn mip(v:Vertex)->@location(0) vec4f {
    return textureSample(img,linearSampler,v.uv);
}
@fragment fn mip3(v:Vertex)->@location(0) vec4f {
    return textureSample(volume,linearSampler,vec3f(v.uv,p.extra.x));
}
@fragment fn blit(v:Vertex)->@location(0) vec4f {
    return textureLoad(img,vec2i(p.rect.xy+v.uv*p.rect.zw),0);
}
@fragment fn depthUpload(v:Vertex)->@builtin(frag_depth) f32 {
    return textureLoad(img,vec2i(v.pos.xy-p.rect.xy),0).r;
}
@fragment fn clear()->@location(0) vec4f {return p.color;}
@fragment fn clearZ()->@builtin(frag_depth) f32 {return p.extra.x;}
@fragment fn quantize(v:Vertex)->@location(0) vec4f {
    let m=array<u32,16>(0,8,2,10,12,4,14,6,3,11,1,9,15,7,13,5);
    let xy=vec2u(v.pos.xy);
    let rank=f32(m[(xy.x&3u)+4u*(xy.y&3u)]);
    let bias=select(0.5,(rank+0.5)/16,p.color.w>0);
    let c=textureLoad(img,vec2i(xy),0);
    let a=select(step(0.5,c.a),floor(c.a*15+0.5)/15,p.color.x==15);
    return vec4f(floor(c.rgb*p.color.rgb+bias)/p.color.rgb,select(a,1.0,p.color.y>31));
}
fn rgb(uv:vec2f)->vec3f {return textureSampleLevel(img,linearSampler,uv,0).rgb;}
fn luma(c:vec3f)->f32 {return dot(c,vec3f(0.299,0.587,0.114));}
@fragment fn post(v:Vertex)->@location(0) vec4f {
    let uv=v.uv;
    let d=1.0/vec2f(textureDimensions(img));
    var c=rgb(uv);
    if(p.extra.x>0){
        let a=luma(rgb(uv-d));
        let b=luma(rgb(uv+d*vec2f(1,-1)));
        let e=luma(rgb(uv+d*vec2f(-1,1)));
        let f=luma(rgb(uv+d));
        let dir=vec2f(e+f-a-b,a+e-b-f);
        let scale=min(abs(dir.x),abs(dir.y))+max((a+b+e+f)/32,1.0/128);
        let stepUV=clamp(dir/scale,vec2f(-8),vec2f(8))*d;
        let near=(rgb(uv-stepUV/6)+rgb(uv+stepUV/6))*0.5;
        let far=near*0.5+(rgb(uv-stepUV*0.5)+rgb(uv+stepUV*0.5))*0.25;
        let lo=min(luma(c),min(min(a,b),min(e,f)));
        let hi=max(luma(c),max(max(a,b),max(e,f)));
        c=select(far,near,luma(far)<lo||luma(far)>hi);
    }
    let x=vec2f(d.x,0);
    let y=vec2f(0,d.y);
    if (p.extra.y<=0.001) {return vec4f(c,1);}
    let n=rgb(uv-y);
    let s=rgb(uv+y);
    let w=rgb(uv-x);
    let e=rgb(uv+x);
    let lo=min(luma(c),min(min(luma(n),luma(s)),min(luma(w),luma(e))));
    let hi=max(luma(c),max(max(luma(n),luma(s)),max(luma(w),luma(e))));
    let contrast=hi-lo;
    let detail=c-(n+s+w+e)*0.25;
    let limit=max(contrast*0.35,0.001);
    let strength=p.extra.y*smoothstep(0.015,0.12,contrast)*limit/max(abs(luma(detail)),limit);
    let result=c+detail*strength;
    let lum=luma(result);
    let pad=contrast*0.25;
    return vec4f(saturate(result+(clamp(lum,max(0.,lo-pad),min(1.,hi+pad))-lum)),1);
}
