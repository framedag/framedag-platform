// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import {
  forwardRef,
  useCallback,
  useEffect,
  useImperativeHandle,
  useRef,
  useState,
} from 'react'
import * as THREE from 'three'
import { OrbitControls } from 'three/examples/jsm/controls/OrbitControls.js'
import { PLYLoader } from 'three/examples/jsm/loaders/PLYLoader.js'
import { GLTFLoader } from 'three/examples/jsm/loaders/GLTFLoader.js'
import { useI18n } from '@/i18n/I18nContext'
import { cn } from '@/lib/utils'
import {
  cameraCenterFromExtrinsic,
  normalizeCameraPoses,
} from '@/lib/reconstruction3d'
import type {
  CameraPosesArtifact,
  ReconstructionPayload,
  Viewer3DStats,
} from '@/lib/types'

export type Viewer3DSourceFormat = 'ply' | 'glb'

export interface Viewer3DHandle {
  resetView: () => void
  capturePng: () => string | null
}

interface Viewer3DProps {
  sourceUrl?: string
  sourceFormat?: Viewer3DSourceFormat
  cameras?: ReconstructionPayload | CameraPosesArtifact | null
  pointSize?: number
  showCameras?: boolean
  showGrid?: boolean
  showAxes?: boolean
  loading?: boolean
  error?: string
  className?: string
  onStats?: (stats: Viewer3DStats) => void
  onViewerError?: (message: string) => void
}

interface SceneRefs {
  scene: THREE.Scene
  camera: THREE.PerspectiveCamera
  renderer: THREE.WebGLRenderer
  controls: OrbitControls
  contentGroup: THREE.Group
  cameraGroup: THREE.Group
  grid: THREE.GridHelper
  axes: THREE.AxesHelper
}

interface ContentStats {
  points: number
  triangles: number
  meshes: number
}

const CAMERA_COLORS = [
  0x38bdf8, 0x22c55e, 0xf59e0b, 0xf472b6, 0xa78bfa, 0xef4444, 0x14b8a6, 0xeab308,
]

function disposeObjectTree(root: THREE.Object3D) {
  root.traverse((obj) => {
    const anyObj = obj as THREE.Mesh & THREE.Points & THREE.Line
    if (anyObj.geometry) anyObj.geometry.dispose()
    const material = anyObj.material
    if (Array.isArray(material)) {
      for (const m of material) disposeMaterial(m)
    } else if (material) {
      disposeMaterial(material)
    }
  })
}

function disposeMaterial(material: THREE.Material) {
  const mat = material as THREE.Material & {
    map?: THREE.Texture | null
    alphaMap?: THREE.Texture | null
  }
  mat.map?.dispose()
  mat.alphaMap?.dispose()
  material.dispose()
}

function makeCameraMatrix(ext: number[][]): THREE.Matrix4 {
  const right = new THREE.Vector3(ext[0][0], ext[0][1], ext[0][2])
  const up = new THREE.Vector3(-ext[1][0], -ext[1][1], -ext[1][2])
  const back = new THREE.Vector3(-ext[2][0], -ext[2][1], -ext[2][2])
  const center = cameraCenterFromExtrinsic(ext) ?? [0, 0, 0]
  return new THREE.Matrix4()
    .makeBasis(right, up, back)
    .setPosition(center[0], center[1], center[2])
}

function makeLabelSprite(text: string, color: number, radius: number): THREE.Sprite {
  const canvas = document.createElement('canvas')
  canvas.width = 160
  canvas.height = 64
  const ctx = canvas.getContext('2d')
  const cssColor = `#${color.toString(16).padStart(6, '0')}`
  if (ctx) {
    ctx.clearRect(0, 0, canvas.width, canvas.height)
    ctx.fillStyle = 'rgba(9, 9, 11, 0.78)'
    ctx.beginPath()
    ctx.roundRect(4, 10, canvas.width - 8, 44, 10)
    ctx.fill()
    ctx.strokeStyle = cssColor
    ctx.lineWidth = 2
    ctx.stroke()
    ctx.fillStyle = '#f4f4f5'
    ctx.font = 'bold 26px ui-monospace, SFMono-Regular, Menlo, monospace'
    ctx.textAlign = 'center'
    ctx.textBaseline = 'middle'
    ctx.fillText(text, canvas.width / 2, 33)
  }
  const texture = new THREE.CanvasTexture(canvas)
  texture.colorSpace = THREE.SRGBColorSpace
  const material = new THREE.SpriteMaterial({
    map: texture,
    transparent: true,
    depthTest: false,
  })
  const sprite = new THREE.Sprite(material)
  const scale = Math.max(radius * 0.28, 0.0001)
  sprite.scale.set(scale, scale * 0.4, 1)
  return sprite
}

function frustumCornersLocal(
  intrinsic: number[][] | null,
  imageSize: [number, number] | null,
  depth: number,
): THREE.Vector3[] {
  if (intrinsic) {
    const fx = intrinsic[0][0]
    const fy = intrinsic[1][1]
    const cx = intrinsic[0][2]
    const cy = intrinsic[1][2]
    const h = imageSize?.[0] ?? Math.max(cy * 2, 1)
    const w = imageSize?.[1] ?? Math.max(cx * 2, 1)
    if (fx > 1e-6 && fy > 1e-6) {
      const px = [
        [0, 0],
        [w, 0],
        [w, h],
        [0, h],
      ]
      return px.map(([u, v]) => {
        // OpenCV camera (x right, y down, z forward) -> Three camera local (x right, y up, z back)
        return new THREE.Vector3(
          ((u - cx) / fx) * depth,
          -((v - cy) / fy) * depth,
          -depth,
        )
      })
    }
  }
  const aspect = imageSize ? imageSize[1] / Math.max(imageSize[0], 1) : 1.5
  const halfW = depth * 0.5 * aspect
  const halfH = depth * 0.5
  return [
    new THREE.Vector3(-halfW, halfH, -depth),
    new THREE.Vector3(halfW, halfH, -depth),
    new THREE.Vector3(halfW, -halfH, -depth),
    new THREE.Vector3(-halfW, -halfH, -depth),
  ]
}

export const Viewer3D = forwardRef<Viewer3DHandle, Viewer3DProps>(function Viewer3D(
  {
    sourceUrl,
    sourceFormat = 'ply',
    cameras,
    pointSize = 3,
    showCameras = true,
    showGrid = true,
    showAxes = true,
    loading = false,
    error = '',
    className,
    onStats,
    onViewerError,
  },
  ref,
) {
  const { t } = useI18n()
  const containerRef = useRef<HTMLDivElement | null>(null)
  const refs = useRef<SceneRefs | null>(null)
  const pointMaterialsRef = useRef<THREE.PointsMaterial[]>([])
  const baseStatsRef = useRef<ContentStats>({ points: 0, triangles: 0, meshes: 0 })
  const cameraCountRef = useRef(0)
  const baseRadiusRef = useRef(1)
  const onStatsRef = useRef(onStats)
  const onViewerErrorRef = useRef(onViewerError)
  const pointSizeRef = useRef(pointSize)
  const [ready, setReady] = useState(false)
  const [localLoading, setLocalLoading] = useState(false)
  const [localError, setLocalError] = useState('')
  const [baseRadius, setBaseRadius] = useState(1)
  const [cameraVersion, setCameraVersion] = useState(0)

  useEffect(() => {
    onStatsRef.current = onStats
    onViewerErrorRef.current = onViewerError
  }, [onStats, onViewerError])

  const computeBBox = useCallback((): THREE.Box3 => {
    const r = refs.current
    const box = new THREE.Box3()
    if (!r) return box
    if (r.contentGroup.children.length > 0) {
      box.expandByObject(r.contentGroup)
    }
    if (r.cameraGroup.children.length > 0) {
      box.expandByObject(r.cameraGroup)
    }
    if (box.isEmpty()) {
      box.set(new THREE.Vector3(-1, -1, -1), new THREE.Vector3(1, 1, 1))
    }
    return box
  }, [])

  const publishStats = useCallback(() => {
    const r = refs.current
    if (!r) return
    const box = computeBBox()
    const center = box.getCenter(new THREE.Vector3())
    const sphere = box.getBoundingSphere(new THREE.Sphere())
    const radius = Math.max(sphere.radius, 0.001)
    onStatsRef.current?.({
      ...baseStatsRef.current,
      cameras: cameraCountRef.current,
      radius,
      center: [center.x, center.y, center.z],
    })
  }, [computeBBox])

  const fitView = useCallback(() => {
    const r = refs.current
    if (!r) return
    const box = computeBBox()
    const center = box.getCenter(new THREE.Vector3())
    const sphere = box.getBoundingSphere(new THREE.Sphere())
    const radius = Math.max(sphere.radius, 0.01)
    const fov = THREE.MathUtils.degToRad(r.camera.fov)
    const dist = (radius / Math.max(Math.sin(fov / 2), 0.1)) * 1.15
    const dir = new THREE.Vector3(0.85, 0.65, 1.0).normalize()
    r.camera.position.copy(center).addScaledVector(dir, dist)
    r.camera.near = Math.max(radius / 1000, 0.0001)
    r.camera.far = Math.max(radius * 500, 100)
    r.camera.updateProjectionMatrix()
    r.controls.target.copy(center)
    r.controls.update()
    const gridScale = Math.max((radius * 4) / 10, 0.0001)
    r.grid.scale.setScalar(gridScale)
    r.grid.position.set(center.x, box.min.y, center.z)
    const axesScale = Math.max(radius * 0.35, 0.0001)
    r.axes.scale.setScalar(axesScale)
    r.axes.position.copy(center)
  }, [computeBBox])

  useImperativeHandle(
    ref,
    () => ({
      resetView: () => fitView(),
      capturePng: () => {
        const r = refs.current
        if (!r) return null
        r.renderer.render(r.scene, r.camera)
        return r.renderer.domElement.toDataURL('image/png')
      },
    }),
    [fitView],
  )

  // Initialize Three.js scene once.
  useEffect(() => {
    const container = containerRef.current
    if (!container) return
    const scene = new THREE.Scene()
    scene.background = new THREE.Color('#09090b')

    const camera = new THREE.PerspectiveCamera(50, 1, 0.001, 10000)
    camera.position.set(1.8, 1.4, 2.2)

    const renderer = new THREE.WebGLRenderer({ antialias: true, preserveDrawingBuffer: true })
    renderer.setPixelRatio(Math.min(window.devicePixelRatio || 1, 2))
    renderer.domElement.style.display = 'block'
    renderer.domElement.style.width = '100%'
    renderer.domElement.style.height = '100%'
    renderer.setClearColor(0x09090b, 1)
    container.appendChild(renderer.domElement)

    const controls = new OrbitControls(camera, renderer.domElement)
    controls.enableDamping = true
    controls.dampingFactor = 0.08
    controls.screenSpacePanning = true
    controls.target.set(0, 0, 0)

    scene.add(new THREE.HemisphereLight(0xffffff, 0x1e293b, 2.2))
    const dirLight = new THREE.DirectionalLight(0xffffff, 2.0)
    dirLight.position.set(4, 8, 6)
    scene.add(dirLight)
    const fillLight = new THREE.DirectionalLight(0x93c5fd, 0.8)
    fillLight.position.set(-5, -3, -4)
    scene.add(fillLight)

    const contentGroup = new THREE.Group()
    contentGroup.name = 'content'
    scene.add(contentGroup)
    const cameraGroup = new THREE.Group()
    cameraGroup.name = 'camera-poses'
    scene.add(cameraGroup)
    const grid = new THREE.GridHelper(10, 20, 0x334155, 0x1e293b)
    scene.add(grid)
    const axes = new THREE.AxesHelper(1)
    scene.add(axes)

    const r: SceneRefs = {
      scene,
      camera,
      renderer,
      controls,
      contentGroup,
      cameraGroup,
      grid,
      axes,
    }
    refs.current = r

    const resize = () => {
      const w = Math.max(container.clientWidth, 1)
      const h = Math.max(container.clientHeight, 1)
      renderer.setSize(w, h, false)
      camera.aspect = w / h
      camera.updateProjectionMatrix()
    }
    resize()
    const ro = new ResizeObserver(resize)
    ro.observe(container)

    let raf = 0
    const animate = () => {
      raf = requestAnimationFrame(animate)
      controls.update()
      renderer.render(scene, camera)
    }
    animate()
    setReady(true)

    return () => {
      cancelAnimationFrame(raf)
      ro.disconnect()
      controls.dispose()
      disposeObjectTree(contentGroup)
      disposeObjectTree(cameraGroup)
      grid.geometry.dispose()
      const gridMat = grid.material
      if (Array.isArray(gridMat)) gridMat.forEach((m) => m.dispose())
      else gridMat.dispose()
      axes.geometry.dispose()
      const axesMat = axes.material
      if (Array.isArray(axesMat)) axesMat.forEach((m) => m.dispose())
      else axesMat.dispose()
      renderer.dispose()
      renderer.domElement.remove()
      refs.current = null
    }
  }, [])

  useEffect(() => {
    pointSizeRef.current = pointSize
    for (const mat of pointMaterialsRef.current) {
      mat.size = pointSize
      mat.needsUpdate = true
    }
  }, [pointSize])

  useEffect(() => {
    if (!refs.current) return
    refs.current.cameraGroup.visible = showCameras
    refs.current.grid.visible = showGrid
    refs.current.axes.visible = showAxes
  }, [showCameras, showGrid, showAxes, ready])

  // Load PLY or GLB content.
  useEffect(() => {
    if (!ready || !refs.current) return
    const r = refs.current
    const target = r.contentGroup
    disposeObjectTree(target)
    target.clear()
    pointMaterialsRef.current = []
    baseStatsRef.current = { points: 0, triangles: 0, meshes: 0 }
    setLocalError('')
    if (!sourceUrl) {
      baseRadiusRef.current = 1
      setBaseRadius(1)
      setCameraVersion((v) => v + 1)
      publishStats()
      return
    }

    let cancelled = false
    setLocalLoading(true)
    const load = async () => {
      try {
        if (sourceFormat === 'ply') {
          const res = await fetch(sourceUrl)
          if (!res.ok) throw new Error(t('Failed to load PLY: HTTP {status}', { status: res.status }))
          const buffer = await res.arrayBuffer()
          if (cancelled) return
          const geometry = new PLYLoader().parse(buffer)
          geometry.computeBoundingBox()
          geometry.computeBoundingSphere()
          const hasColor = geometry.hasAttribute('color')
          const isMesh = Boolean(geometry.index) && (geometry.index?.count ?? 0) > 0
          let object: THREE.Object3D
          const posCount = geometry.getAttribute('position')?.count ?? 0
          if (isMesh) {
            if (!geometry.hasAttribute('normal')) geometry.computeVertexNormals()
            const material = new THREE.MeshStandardMaterial({
              vertexColors: hasColor,
              roughness: 0.82,
              metalness: 0.05,
              side: THREE.DoubleSide,
              color: hasColor ? 0xffffff : 0x93c5fd,
            })
            object = new THREE.Mesh(geometry, material)
            baseStatsRef.current = {
              points: 0,
              triangles: Math.floor((geometry.index?.count ?? posCount) / 3),
              meshes: 1,
            }
          } else {
            const material = new THREE.PointsMaterial({
              size: pointSizeRef.current,
              sizeAttenuation: false,
              vertexColors: hasColor,
              color: hasColor ? 0xffffff : 0x38bdf8,
            })
            pointMaterialsRef.current.push(material)
            object = new THREE.Points(geometry, material)
            baseStatsRef.current = { points: posCount, triangles: 0, meshes: 1 }
          }
          object.name = 'ploaded-content'
          target.add(object)
        } else {
          const gltf = await new GLTFLoader().loadAsync(sourceUrl)
          if (cancelled) {
            disposeObjectTree(gltf.scene)
            return
          }
          let points = 0
          let triangles = 0
          let meshes = 0
          gltf.scene.traverse((obj) => {
            const asPoints = obj as THREE.Points
            if (asPoints.isPoints) {
              meshes += 1
              const geo = asPoints.geometry
              const pos = geo?.getAttribute('position')
              points += pos?.count ?? 0
              const material = asPoints.material as THREE.PointsMaterial
              if (material) {
                material.size = pointSizeRef.current
                material.sizeAttenuation = false
                material.vertexColors = Boolean(geo?.hasAttribute('color'))
                material.needsUpdate = true
                pointMaterialsRef.current.push(material)
              }
            } else if ((obj as THREE.Mesh).isMesh) {
              meshes += 1
              const mesh = obj as THREE.Mesh
              const geo = mesh.geometry
              const pos = geo?.getAttribute('position')
              if (geo?.index) triangles += Math.floor(geo.index.count / 3)
              else if (pos) triangles += Math.floor(pos.count / 3)
              const mat = mesh.material
              const mats = Array.isArray(mat) ? mat : mat ? [mat] : []
              for (const m of mats) {
                const std = m as THREE.MeshStandardMaterial
                if (geo?.hasAttribute('color') && 'vertexColors' in std) {
                  std.vertexColors = true
                  std.needsUpdate = true
                }
              }
            }
          })
          target.add(gltf.scene)
          baseStatsRef.current = { points, triangles, meshes }
        }

        const box = new THREE.Box3().setFromObject(target)
        const sphere = box.getBoundingSphere(new THREE.Sphere())
        const radius = Math.max(sphere.radius, 0.01)
        baseRadiusRef.current = radius
        setBaseRadius(radius)
        setCameraVersion((v) => v + 1)
      } catch (err) {
        if (cancelled) return
        const msg = err instanceof Error ? err.message : String(err)
        setLocalError(msg)
        onViewerErrorRef.current?.(msg)
      } finally {
        if (!cancelled) setLocalLoading(false)
      }
    }
    void load()

    return () => {
      cancelled = true
    }
  }, [ready, sourceUrl, sourceFormat, publishStats])

  // Rebuild camera pose frustums.
  useEffect(() => {
    if (!ready || !refs.current) return
    const r = refs.current
    const group = r.cameraGroup
    disposeObjectTree(group)
    group.clear()
    group.visible = showCameras

    const normalized = normalizeCameraPoses(cameras)
    if (!normalized || !showCameras) {
      cameraCountRef.current = normalized?.extrinsics.length ?? 0
      publishStats()
      fitView()
      return
    }
    const baseBox = new THREE.Box3()
    if (r.contentGroup.children.length > 0) {
      baseBox.setFromObject(r.contentGroup)
    }
    const baseCenter = baseBox.getCenter(new THREE.Vector3())
    let sceneRadius = Math.max(baseRadius, 0.01)
    if (!baseBox.isEmpty()) {
      for (const ext of normalized.extrinsics) {
        const c = cameraCenterFromExtrinsic(ext)
        if (!c) continue
        const dist = new THREE.Vector3(c[0], c[1], c[2]).distanceTo(baseCenter)
        sceneRadius = Math.max(sceneRadius, dist + baseRadius)
      }
    }
    const depth = Math.max(sceneRadius * 0.14, 0.0001)
    const centers: THREE.Vector3[] = []
    const labelStep = Math.max(1, Math.ceil(normalized.extrinsics.length / 16))
    const labelScaleRadius = sceneRadius

    normalized.extrinsics.forEach((ext, index) => {
      const color = CAMERA_COLORS[index % CAMERA_COLORS.length]
      const intrinsic = normalized.intrinsics?.[index] ?? null
      const corners = frustumCornersLocal(intrinsic, normalized.imageSize, depth)
      const origin = new THREE.Vector3(0, 0, 0)
      const positions: number[] = []
      for (const corner of corners) {
        positions.push(origin.x, origin.y, origin.z, corner.x, corner.y, corner.z)
      }
      for (let i = 0; i < corners.length; i++) {
        const a = corners[i]
        const b = corners[(i + 1) % corners.length]
        positions.push(a.x, a.y, a.z, b.x, b.y, b.z)
      }
      const node = new THREE.Group()
      node.matrixAutoUpdate = false
      node.matrix.copy(makeCameraMatrix(ext))
      const lineGeo = new THREE.BufferGeometry()
      lineGeo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3))
      const lineMat = new THREE.LineBasicMaterial({
        color,
        transparent: true,
        opacity: 0.95,
      })
      node.add(new THREE.LineSegments(lineGeo, lineMat))

      const centerGeo = new THREE.SphereGeometry(Math.max(sceneRadius * 0.009, 0.0001), 8, 8)
      const centerMat = new THREE.MeshBasicMaterial({ color })
      const marker = new THREE.Mesh(centerGeo, centerMat)
      node.add(marker)

      // Draw local camera axes (OpenCV x=red, y=green, z=blue).
      const axisLen = depth * 0.35
      const axisGeo = new THREE.BufferGeometry()
      axisGeo.setAttribute(
        'position',
        new THREE.Float32BufferAttribute(
          [
            0, 0, 0, axisLen, 0, 0,
            0, 0, 0, 0, axisLen, 0,
            0, 0, 0, 0, 0, axisLen,
          ],
          3,
        ),
      )
      const axisMat = new THREE.LineBasicMaterial({ color, transparent: true, opacity: 0.55 })
      node.add(new THREE.LineSegments(axisGeo, axisMat))

      group.add(node)

      const center = cameraCenterFromExtrinsic(ext) ?? [0, 0, 0]
      centers.push(new THREE.Vector3(center[0], center[1], center[2]))

      if (index % labelStep === 0) {
        const label = makeLabelSprite(`#${normalized.frameIds[index] ?? index}`, color, labelScaleRadius)
        label.position.set(center[0], center[1] + sceneRadius * 0.06, center[2])
        group.add(label)
      }
    })

    // Camera center trajectory.
    if (centers.length >= 2) {
      const pathGeo = new THREE.BufferGeometry().setFromPoints(centers)
      const pathMat = new THREE.LineBasicMaterial({
        color: 0x94a3b8,
        transparent: true,
        opacity: 0.55,
      })
      group.add(new THREE.Line(pathGeo, pathMat))
    } else if (centers.length === 1) {
      // Single camera marker already present in node.
    }

    cameraCountRef.current = normalized.extrinsics.length
    group.visible = showCameras
    publishStats()
    fitView()
  }, [ready, cameras, showCameras, baseRadius, cameraVersion, publishStats, fitView])

  const busy = loading || localLoading
  const shownError = error || localError

  return (
    <div
      ref={containerRef}
      className={cn(
        'relative w-full h-full min-h-[420px] overflow-hidden rounded-md bg-zinc-950',
        className,
      )}
    >
      {busy && (
        <div className="absolute inset-0 z-10 flex items-center justify-center bg-zinc-950/60 text-xs text-zinc-300">
          {t('Loading 3D scene...')}
        </div>
      )}
      {shownError && (
        <div className="absolute inset-x-4 bottom-4 z-10 rounded-md border border-red-500/40 bg-red-950/80 px-3 py-2 text-xs text-red-200">
          {shownError}
        </div>
      )}
    </div>
  )
})
